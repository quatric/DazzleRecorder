/*
 * DazzleRecorder for old Macs: Mac OS X 10.3 on PowerPC and 10.4 on Intel, up
 * to 10.8 (10.9 and later run the regular app, viewer.m).
 *
 * It is the same recorder (app_core.c does the device, sound, recording and
 * snapshots) under a Cocoa window written for the oldest AppKit: manual
 * retain/release, no blocks, no Auto Layout, no layers. The preview is an
 * OpenGL view that takes the Dazzle's YUYV frames as they come and lets the
 * graphics card convert them to RGB (GL_APPLE_ycbcr_422, which every Mac with
 * Quartz Extreme has), so a G4 is not spending its time on colour maths.
 *
 * Recording formats: on PowerPC, DV (the default: iMovie's own format and
 * cheap to encode) or MPEG-2 with a lighter encoder setting; H.264 is left out
 * because x264 cannot keep up with live video on a G4 or G5. On Intel,
 * MPEG-2 (the default), H.264 or DV.
 */
#import <Cocoa/Cocoa.h>
#import <OpenGL/gl.h>
#import <OpenGL/glext.h>
#include <string.h>

#include "app_core.h"
#include "upscale.h"
#include "updater.h"
#include "recorder.h"

#ifndef GL_YCBCR_422_APPLE
#define GL_YCBCR_422_APPLE 0x85B9
#endif
#ifndef GL_UNSIGNED_SHORT_8_8_APPLE
#define GL_UNSIGNED_SHORT_8_8_APPLE 0x85BA
#define GL_UNSIGNED_SHORT_8_8_REV_APPLE 0x85BB
#endif
#ifndef GL_UNSIGNED_INT_8_8_8_8_REV
#define GL_UNSIGNED_INT_8_8_8_8_REV 0x8367
#endif
#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

/* Y0 Cb Y1 Cr bytes (YUYV). Tested on a little-endian GPU: _REV gives the right colours and the plain type
 * (Cb Y Cr Y) mixes luma into chroma, a green and purple outline of everything. The driver describes the
 * short, not the memory, so the same type serves PowerPC. */
#define YUYV_TYPE GL_UNSIGNED_SHORT_8_8_REV_APPLE

#define TEX_SIZE 1024 /* power of two, holds 720x576 */

static app_t *g_app;

/* recording formats offered on this CPU, the first is the default */
#ifdef __ppc__
static const int kFormats[] = { REC_DV, REC_MPEG2, REC_UTVIDEO };
#else
static const int kFormats[] = { REC_MPEG2, REC_H264, REC_DV, REC_UTVIDEO };
#endif
#define NFORMATS ((int)(sizeof(kFormats) / sizeof(kFormats[0])))

static NSString *format_name(int codec)
{
    return codec == REC_UTVIDEO ? @"Lossless (Ut Video)" : codec == REC_DV ? @"DV" : codec == REC_H264 ? @"H.264" : @"MPEG-2";
}

/* ---- preview ---- */

@interface PreviewView : NSOpenGLView {
    int _w, _h;
    uint8_t *_buf;
    uint64_t _seq;
    GLuint _tex;
    BOOL _glReady, _ycbcr, _wide, _haveFrame;
}
- (void)setFrameWidth:(int)w height:(int)h;
- (void)setWidescreen:(BOOL)on;
- (void)poll;
- (void)clear;
- (void)drawPicture;
@end

static const char *const kPicNames[5] = { "Brightness", "Contrast", "Hue", "Saturation", "Sharpness" };
static const int kPicDefault[5] = { 128, 128, 128, 128, 0 };
static NSSlider *g_picSlider[5];

@implementation PreviewView
- (id)initWithFrame:(NSRect)frame
{
    NSOpenGLPixelFormatAttribute attrs[] = { NSOpenGLPFADoubleBuffer, NSOpenGLPFAColorSize, 24, 0 };
    NSOpenGLPixelFormat *pf = [[[NSOpenGLPixelFormat alloc] initWithAttributes:attrs] autorelease];
    if ((self = [super initWithFrame:frame pixelFormat:pf])) {
        _w = 720;
        _h = 480;
    }
    return self;
}

- (void)dealloc
{
    free(_buf);
    [super dealloc];
}

- (void)setFrameWidth:(int)w height:(int)h
{
    _w = w;
    _h = h;
    free(_buf);
    _buf = calloc((size_t)w * h, 4);
}

- (void)setWidescreen:(BOOL)on
{
    _wide = on;
    [self setNeedsDisplay:YES];
}

- (BOOL)isOpaque { return YES; }

- (void)setupGL
{
    [[self openGLContext] makeCurrentContext];
    GLint one = 1; /* wait for the screen's refresh when swapping, so frames are not torn */
    [[self openGLContext] setValues:&one forParameter:NSOpenGLCPSwapInterval];
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    _ycbcr = ext && strstr(ext, "GL_APPLE_ycbcr_422") != NULL;
    /* `defaults write <bundle id> softwareColor -bool YES` converts on the CPU instead of the card */
    if ([[NSUserDefaults standardUserDefaults] boolForKey:@"softwareColor"])
        _ycbcr = NO;
    app_set_preview_yuyv(g_app, _ycbcr); /* otherwise app_core converts to RGB itself */
    _seq = 0;
    glGenTextures(1, &_tex);
    glBindTexture(GL_TEXTURE_2D, _tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, TEX_SIZE, TEX_SIZE, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, NULL);
    _glReady = YES;
}

/* takes a new frame, if there is one, onto the texture and draws */
- (void)poll
{
    if (!g_app || !_buf || ![self window] || ![[self window] isVisible])
        return;
    if (!_glReady)
        [self setupGL];
    [[self openGLContext] makeCurrentContext];
    int got = _ycbcr ? app_get_frame_yuyv(g_app, _buf, &_seq) : app_get_frame(g_app, (uint32_t *)(void *)_buf, &_seq);
    if (!got)
        return;
    glBindTexture(GL_TEXTURE_2D, _tex);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, _w);
    if (_ycbcr)
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, _w, _h, GL_YCBCR_422_APPLE, YUYV_TYPE, _buf);
    else
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, _w, _h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, _buf);
    _haveFrame = YES;
    [self drawPicture];
}

- (void)clear
{
    _haveFrame = NO;
    if (!_glReady)
        return;
    [[self openGLContext] makeCurrentContext];
    [self drawPicture];
}

- (void)drawPicture
{
    NSRect b = [self bounds];
    float W = (float)b.size.width, H = (float)b.size.height;
    glViewport(0, 0, (GLsizei)W, (GLsizei)H);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (_haveFrame && W > 0 && H > 0) {
        /* 720 BT.601 samples span a 4:3 picture: fit a 4:3 (or 16:9) rectangle */
        float ar = _wide ? 16.0f / 9 : 4.0f / 3, w = W, h = W / ar;
        if (h > H) {
            h = H;
            w = H * ar;
        }
        float x0 = -w / W, x1 = w / W, y0 = -h / H, y1 = h / H;
        float u = (float)_w / TEX_SIZE, v = (float)_h / TEX_SIZE;
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, _tex);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glBegin(GL_QUADS);
        glTexCoord2f(0, v); glVertex2f(x0, y0);
        glTexCoord2f(u, v); glVertex2f(x1, y0);
        glTexCoord2f(u, 0); glVertex2f(x1, y1);
        glTexCoord2f(0, 0); glVertex2f(x0, y1);
        glEnd();
        glDisable(GL_TEXTURE_2D);
    }
    [[self openGLContext] flushBuffer];
}

- (void)drawRect:(NSRect)r
{
    (void)r;
    if (!_glReady && g_app)
        [self setupGL];
    [[self openGLContext] makeCurrentContext];
    [self drawPicture];
}

- (void)rightMouseDown:(NSEvent *)e
{
    (void)e;
    if ([[NSUserDefaults standardUserDefaults] boolForKey:@"rightClickSnapshot"])
        [NSApp sendAction:@selector(snapshot:) to:[NSApp delegate] from:self];
}
@end

/* ---- level meters (NSLevelIndicator needs 10.4) ---- */

@interface MeterView : NSView {
    float _v[2]; /* 0..1 */
}
- (void)setLeft:(float)l right:(float)r;
@end

@implementation MeterView
- (void)setLeft:(float)l right:(float)r
{
    if (l == _v[0] && r == _v[1])
        return;
    _v[0] = l;
    _v[1] = r;
    [self setNeedsDisplay:YES];
}

- (void)drawRect:(NSRect)rect
{
    (void)rect;
    NSRect b = [self bounds];
    float bar = (float)floor((b.size.height - 3) / 2);
    int c;
    for (c = 0; c < 2; c++) {
        NSRect r = NSMakeRect(0, c ? 0 : bar + 3, b.size.width, bar);
        [[NSColor colorWithCalibratedWhite:0.2f alpha:1] set];
        NSRectFill(r);
        float v = _v[c];
        NSRect f = r;
        f.size.width = (float)floor(r.size.width * (v < 0.8f ? v : 0.8f));
        [[NSColor colorWithCalibratedRed:0.2f green:0.8f blue:0.2f alpha:1] set];
        NSRectFill(f);
        if (v > 0.8f) {
            f.origin.x = r.size.width * 0.8f;
            f.size.width = (float)floor(r.size.width * ((v < 0.95f ? v : 0.95f) - 0.8f));
            [[NSColor colorWithCalibratedRed:0.95f green:0.8f blue:0.1f alpha:1] set];
            NSRectFill(f);
        }
        if (v > 0.95f) {
            f.origin.x = r.size.width * 0.95f;
            f.size.width = (float)floor(r.size.width * (v - 0.95f));
            [[NSColor colorWithCalibratedRed:0.9f green:0.15f blue:0.1f alpha:1] set];
            NSRectFill(f);
        }
    }
}
@end

/* ---- the window ---- */

@interface Controller : NSObject {
    NSWindow *_window;
    PreviewView *_preview;
    NSView *_bar;
    NSPopUpButton *_input, *_format, *_quality, *_audio;
    NSMenu *_upscaleMenu;
    NSComboBox *_stopAfter;
    NSSlider *_volume;
    NSButton *_deint, *_wide, *_previewCheck, *_monitor, *_record, *_folderButton;
    NSWindow *_ccWindow;
    NSTextView *_ccText;
    uint64_t _ccCursor;
    NSTextField *_time, *_status;
    MeterView *_meters;
    NSTimer *_timer;
    NSString *_folder;
    BOOL _finishing;
    int _ticks;
    double _level[2];
}
- (NSTextField *)label:(NSString *)s;
@end

static NSTextField *make_label(NSString *s)
{
    NSTextField *l = [[[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 10, 17)] autorelease];
    [l setStringValue:s];
    [l setBezeled:NO];
    [l setDrawsBackground:NO];
    [l setEditable:NO];
    [l setSelectable:NO];
    [l setFont:[NSFont systemFontOfSize:[NSFont systemFontSize]]];
    [l sizeToFit];
    return l;
}

static NSButton *make_button(NSString *title, id target, SEL action, BOOL checkbox)
{
    NSButton *b = [[[NSButton alloc] initWithFrame:NSMakeRect(0, 0, 10, 24)] autorelease];
    [b setButtonType:checkbox ? NSSwitchButton : NSMomentaryPushInButton];
    if (!checkbox)
        [b setBezelStyle:NSRoundedBezelStyle];
    [b setFont:[NSFont systemFontOfSize:[NSFont systemFontSize]]];
    [b setTitle:title];
    [b setTarget:target];
    [b setAction:action];
    [b sizeToFit];
    return b;
}

static NSPopUpButton *make_popup(NSArray *items, id target, SEL action)
{
    NSPopUpButton *p = [[[NSPopUpButton alloc] initWithFrame:NSMakeRect(0, 0, 10, 26) pullsDown:NO] autorelease];
    [p setFont:[NSFont systemFontOfSize:[NSFont systemFontSize]]];
    [p addItemsWithTitles:items];
    [p setTarget:target];
    [p setAction:action];
    [p sizeToFit];
    return p;
}

static void rec_done(void *user, int ok, const char *path);

@implementation Controller

- (NSUserDefaults *)ud { return [NSUserDefaults standardUserDefaults]; }

- (int)selectedCodec
{
    int i = (int)[_format indexOfSelectedItem];
    return kFormats[i < 0 || i >= NFORMATS ? 0 : i];
}

- (void)fillQuality
{
    int codec = [self selectedCodec], q = (int)[[self ud] integerForKey:@"quality"];
    [_quality removeAllItems];
    if (codec == REC_DV) {
        [_quality addItemWithTitle:@"25 Mbit/s (DV)"];
    } else if (codec == REC_UTVIDEO) {
        [_quality addItemWithTitle:@"About 90 Mbit/s"];
    } else if (codec == REC_H264) {
        int i;
        for (i = 0; i < REC_H264_LEVELS; i++)
            [_quality addItemWithTitle:[NSString stringWithUTF8String:rec_h264_levels[i].name]];
    } else {
        [_quality addItemsWithTitles:[NSArray arrayWithObjects:@"Standard (6 Mbit/s)", @"High (8 Mbit/s)",
                                                               @"Maximum (9.5 Mbit/s)", nil]];
    }
    int qmax = codec == REC_H264 ? REC_H264_LEVELS - 1 : 2;
    [_quality selectItemAtIndex:codec == REC_DV || codec == REC_UTVIDEO ? 0 : q < 0 ? 0 : q > qmax ? qmax : q];
    [_quality setEnabled:codec != REC_DV && codec != REC_UTVIDEO && !app_is_recording(g_app)];
}

/* sizes a control to its content, with a few points spare (text measured exactly can lose its last letter) */
static void fit(NSView *v, float minw, float maxw)
{
    if ([v respondsToSelector:@selector(sizeToFit)])
        [(NSControl *)v sizeToFit];
    NSRect f = [v frame];
    f.size.width = (float)ceil(f.size.width) + 4;
    if (f.size.width < minw)
        f.size.width = minw;
    if (maxw > 0 && f.size.width > maxw)
        f.size.width = maxw;
    [v setFrame:f];
}

/* places views left to right, vertically centred on a row, from x; returns where it ended */
static float place_row(NSArray *views, float x, float y, float h, float gap)
{
    unsigned i;
    for (i = 0; i < [views count]; i++) {
        NSView *v = [views objectAtIndex:i];
        if ([v isKindOfClass:[NSNumber class]]) { /* extra space */
            x += [(NSNumber *)v floatValue];
            continue;
        }
        NSRect f = [v frame];
        f.origin.x = x;
        f.origin.y = (float)floor(y + (h - f.size.height) / 2);
        [v setFrame:f];
        x += f.size.width + gap;
    }
    return x;
}

- (void)layoutBar
{
    NSRect b = [_bar bounds];
    NSArray *row1 = [NSArray arrayWithObjects:[self label:@"Input"], _input, [NSNumber numberWithFloat:8], _deint, _wide, _previewCheck,
                                              [NSNumber numberWithFloat:8], [self label:@"Format"], _format,
                                              [self label:@"Quality"], _quality, [NSNumber numberWithFloat:8],
                                              [self label:@"Save to"], _folderButton, nil];
    NSArray *row2 = [NSArray arrayWithObjects:_record, _time, _meters, _monitor, _volume, [self label:@"Audio"], _audio,
                                              [self label:@"Stop after"], _stopAfter, nil];
    unsigned i;
    for (i = 0; i < [row1 count]; i++) {
        id v = [row1 objectAtIndex:i];
        if (v != _folderButton && ![v isKindOfClass:[NSNumber class]])
            fit(v, 0, 0);
    }
    fit(_folderButton, 60, 200);
    fit(_record, 100, 0);
    fit(_time, 0, 0);
    fit(_monitor, 0, 0);
    fit([self label:@"Audio"], 0, 0);
    fit(_audio, 0, 0);
    fit([self label:@"Stop after"], 0, 0);
    {
        NSRect sf2 = [_stopAfter frame];
        sf2.size.width = 120;
        [_stopAfter setFrame:sf2];
    }
    place_row(row1, 12, 42, 26, 6);
    float x = place_row(row2, 12, 6, 28, 12);
    NSRect sf = [_status frame];
    sf.origin.x = x;
    sf.origin.y = 11;
    sf.size.width = b.size.width - x - 12;
    [_status setFrame:sf];
}

/* the row labels are made once and kept in the bar */
- (NSTextField *)label:(NSString *)s
{
    NSArray *subs = [_bar subviews];
    unsigned i;
    for (i = 0; i < [subs count]; i++) {
        id v = [subs objectAtIndex:i];
        if ([v isKindOfClass:[NSTextField class]] && v != _time && v != _status && [[v stringValue] isEqualToString:s])
            return v;
    }
    NSTextField *l = make_label(s);
    [_bar addSubview:l];
    return l;
}

- (void)pictureChanged:(id)s
{
    app_set_picture(g_app, (int)[s tag], [s intValue]);
    [[NSUserDefaults standardUserDefaults] setInteger:[s intValue] forKey:[NSString stringWithFormat:@"picture%d", (int)[s tag]]];
}

- (void)resetPicture:(id)sender
{
    int i;
    for (i = 0; i < 5; i++) {
        app_set_picture(g_app, i, -1);
        [g_picSlider[i] setIntValue:kPicDefault[i]];
        [[NSUserDefaults standardUserDefaults] removeObjectForKey:[NSString stringWithFormat:@"picture%d", i]];
    }
}

/* the saved picture settings go to the capture device */
- (void)restorePicture
{
    int i;
    for (i = 0; i < 5; i++)
        if ([[NSUserDefaults standardUserDefaults] objectForKey:[NSString stringWithFormat:@"picture%d", i]])
            app_set_picture(g_app, i, [g_picSlider[i] intValue]);
}

- (void)addPictureSlidersTo:(NSMenu *)adv
{
    int i;
    if (![NSMenuItem instancesRespondToSelector:@selector(setView:)]) /* views in menus: 10.5 and later */
        return;
    [adv addItem:[NSMenuItem separatorItem]];
    for (i = 0; i < 5; i++) {
        NSView *v = [[[NSView alloc] initWithFrame:NSMakeRect(0, 0, 250, 22)] autorelease];
        NSTextField *l = [[[NSTextField alloc] initWithFrame:NSMakeRect(14, 2, 74, 17)] autorelease];
        NSSlider *s = [[[NSSlider alloc] initWithFrame:NSMakeRect(90, 1, 150, 20)] autorelease];
        NSMenuItem *it = [[[NSMenuItem alloc] initWithTitle:@"" action:NULL keyEquivalent:@""] autorelease];
        id saved = [[NSUserDefaults standardUserDefaults] objectForKey:[NSString stringWithFormat:@"picture%d", i]];
        [l setStringValue:[NSString stringWithUTF8String:kPicNames[i]]];
        [l setBezeled:NO]; [l setDrawsBackground:NO]; [l setEditable:NO]; [l setSelectable:NO];
        [s setMinValue:0]; [s setMaxValue:255]; [s setContinuous:YES]; [s setTag:i];
        [s setIntValue:saved ? [saved intValue] : kPicDefault[i]];
        [s setTarget:self]; [s setAction:@selector(pictureChanged:)];
        [v addSubview:l];
        [v addSubview:s];
        g_picSlider[i] = s;
        [it performSelector:@selector(setView:) withObject:v];
        [adv addItem:it];
    }
    [[adv addItemWithTitle:@"Reset Picture" action:@selector(resetPicture:) keyEquivalent:@""] setTarget:self];
}

/* ---- upscaled H.264 recordings ---- */

- (void)syncUpscaleMenu
{
    char spec[32];
    int i, choice;
    app_setting_str("upscale", spec, sizeof(spec), "");
    choice = upscale_choice(spec);
    for (i = 0; i < [_upscaleMenu numberOfItems]; i++)
        [[_upscaleMenu itemAtIndex:i] setState:i == choice ? NSOnState : NSOffState];
    [[_upscaleMenu itemAtIndex:UPSCALE_CUSTOM]
        setTitle:choice == UPSCALE_CUSTOM ? [NSString stringWithFormat:@"Custom (%s)...", spec]
                                          : [NSString stringWithUTF8String:upscale_choice_names[UPSCALE_CUSTOM]]];
}

- (void)upscaleChosen:(id)sender
{
    int choice = (int)[_upscaleMenu indexOfItem:sender];
    if (choice < 0 || app_is_recording(g_app))
        return;
    if (choice != UPSCALE_CUSTOM) {
        app_set_setting_str("upscale", upscale_choice_specs[choice]);
    } else {
        char spec[32];
        upscale_t u;
        NSAlert *a = [[[NSAlert alloc] init] autorelease];
        NSTextField *f = [[[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 160, 22)] autorelease];
        app_setting_str("upscale", spec, sizeof(spec), "");
        [f setStringValue:upscale_choice(spec) == UPSCALE_CUSTOM ? [NSString stringWithUTF8String:spec] : @"1280x960"];
        [a setMessageText:@"Custom recording size"];
        [a setInformativeText:@"WIDTHxHEIGHT, from 160x120 to 7680x4320."];
        if (![a respondsToSelector:@selector(setAccessoryView:)]) { /* before 10.5 */
            NSBeep();
            return;
        }
        [a setAccessoryView:f];
        [a addButtonWithTitle:@"OK"];
        [a addButtonWithTitle:@"Cancel"];
        if ([a runModal] != NSAlertFirstButtonReturn)
            return;
        if (upscale_parse([[f stringValue] UTF8String], 4, 3, &u) == 1)
            app_set_setting_str("upscale", [[f stringValue] UTF8String]);
        else
            NSBeep();
    }
    [self syncUpscaleMenu];
}

- (void)buildMenu
{
    NSMenu *bar = [[[NSMenu alloc] initWithTitle:@""] autorelease];
    NSMenuItem *appItem = [[[NSMenuItem alloc] initWithTitle:@"" action:NULL keyEquivalent:@""] autorelease];
    NSMenu *appMenu = [[[NSMenu alloc] initWithTitle:@"DazzleRecorder"] autorelease];
    [appMenu addItemWithTitle:@"Hide DazzleRecorder" action:@selector(hide:) keyEquivalent:@"h"];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"Quit DazzleRecorder" action:@selector(terminate:) keyEquivalent:@"q"];
    [appItem setSubmenu:appMenu];
    [bar addItem:appItem];

    NSMenuItem *fileItem = [[[NSMenuItem alloc] initWithTitle:@"File" action:NULL keyEquivalent:@""] autorelease];
    NSMenu *file = [[[NSMenu alloc] initWithTitle:@"File"] autorelease];
    [[file addItemWithTitle:@"Start/Stop Recording" action:@selector(toggleRecord:) keyEquivalent:@"r"] setTarget:self];
    [[file addItemWithTitle:@"Save Snapshot" action:@selector(snapshot:) keyEquivalent:@"s"] setTarget:self];
    [[file addItemWithTitle:@"Right-Click Saves Snapshot" action:@selector(toggleRightClickSnapshot:) keyEquivalent:@""]
        setTarget:self];
    [file addItem:[NSMenuItem separatorItem]];
    [[file addItemWithTitle:@"Choose Recording Folder..." action:@selector(chooseFolder:) keyEquivalent:@""]
        setTarget:self];
    [[file addItemWithTitle:@"Show Recordings in Finder" action:@selector(revealFolder:) keyEquivalent:@""]
        setTarget:self];
    [file addItem:[NSMenuItem separatorItem]];
    [file addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    NSMenuItem *upItem = [file addItemWithTitle:@"Upscale H.264 Recordings" action:NULL keyEquivalent:@""];
    _upscaleMenu = [[[NSMenu alloc] initWithTitle:@"Upscale H.264 Recordings"] autorelease];
    int u;
    for (u = 0; u < UPSCALE_CHOICES; u++)
        [[_upscaleMenu addItemWithTitle:[NSString stringWithUTF8String:upscale_choice_names[u]]
                                 action:@selector(upscaleChosen:)
                          keyEquivalent:@""] setTarget:self];
    [file setSubmenu:_upscaleMenu forItem:upItem];
    [self syncUpscaleMenu];
    [fileItem setSubmenu:file];
    [bar addItem:fileItem];

    NSMenuItem *advItem = [[[NSMenuItem alloc] initWithTitle:@"Advanced" action:NULL keyEquivalent:@""] autorelease];
    NSMenu *adv = [[[NSMenu alloc] initWithTitle:@"Advanced"] autorelease];
    [[adv addItemWithTitle:@"Show Line 21" action:@selector(line21Changed:) keyEquivalent:@""] setTarget:self];
    [[adv addItemWithTitle:@"Decode Captions" action:@selector(captionsChanged:) keyEquivalent:@""] setTarget:self];
    [adv addItem:[NSMenuItem separatorItem]];
    [[adv addItemWithTitle:@"Show Caption Log" action:@selector(showCaptionLog:) keyEquivalent:@"l"] setTarget:self];
    [[adv addItemWithTitle:@"Clear Caption Log" action:@selector(clearCaptionLog:) keyEquivalent:@"k"] setTarget:self];
    [self addPictureSlidersTo:adv];
    [advItem setSubmenu:adv];
    [bar addItem:advItem];

    [NSApp setMainMenu:bar];
    if ([NSApp respondsToSelector:@selector(setAppleMenu:)]) /* 10.3 needs it to treat the first menu as the app menu */
        [NSApp performSelector:@selector(setAppleMenu:) withObject:appMenu];
}

- (void)updateTitle
{
    [_window setTitle:[NSString stringWithFormat:@"DazzleRecorder - %@ %@", [_input titleOfSelectedItem],
                                                 app_is_pal(g_app) ? @"PAL 720x576" : @"NTSC 720x480"]];
}

- (void)updateFolderButton
{
    [_folderButton setTitle:[[NSFileManager defaultManager] displayNameAtPath:_folder]];
    [_folderButton setToolTip:_folder];
    [self layoutBar];
}

- (void)setStatus:(NSString *)s
{
    [_status setStringValue:s ? s : @""];
}

- (void)buildWindow
{
    NSUserDefaults *ud = [self ud];
    int barH = 76;
    /* short screens: keep the controls clear of the Dock */
    float maxH = (float)[[NSScreen mainScreen] visibleFrame].size.height - 60;
    NSRect frame = NSMakeRect(0, 0, 800, 600 + barH > maxH ? maxH : 600 + barH);
    _window = [[NSWindow alloc] initWithContentRect:frame
                                          styleMask:NSTitledWindowMask | NSClosableWindowMask |
                                                    NSMiniaturizableWindowMask | NSResizableWindowMask
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    [_window setDelegate:self];
    [_window setMinSize:NSMakeSize(860, 300 + barH)];
    NSView *content = [_window contentView];

    _preview = [[[PreviewView alloc] initWithFrame:NSMakeRect(0, barH, 800, 600)] autorelease];
    [_preview setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
    [_preview setFrameWidth:app_width(g_app) height:app_height(g_app)];
    [_preview setWidescreen:[ud boolForKey:@"widescreen"]];
    [content addSubview:_preview];

    _bar = [[[NSView alloc] initWithFrame:NSMakeRect(0, 0, 800, barH)] autorelease];
    [_bar setAutoresizingMask:NSViewWidthSizable | NSViewMaxYMargin];
    [content addSubview:_bar];

    _input = make_popup([NSArray arrayWithObjects:@"Composite", @"S-Video", nil], self, @selector(inputChanged:));
    [_input selectItemAtIndex:[ud integerForKey:@"input"] == 1 ? 1 : 0];
    _deint = make_button(@"Deinterlace", self, @selector(deinterlaceChanged:), YES);
    [_deint setState:[ud boolForKey:@"deinterlace"] ? NSOnState : NSOffState];
    [_deint setToolTip:@"Preview and recording. Off records interlaced video, as on a DVD."];
    _wide = make_button(@"Widescreen", self, @selector(widescreenChanged:), YES);
    [_wide setState:[ud boolForKey:@"widescreen"] ? NSOnState : NSOffState];
    [_wide setToolTip:@"Stretch the picture to 16:9 in the preview, snapshots and recordings."];

    NSMutableArray *names = [NSMutableArray array];
    int i, fmt = (int)[ud integerForKey:@"format"], sel = 0;
    for (i = 0; i < NFORMATS; i++) {
        [names addObject:format_name(kFormats[i])];
        if (kFormats[i] == fmt)
            sel = i;
    }
    _format = make_popup(names, self, @selector(formatChanged:));
    [_format selectItemAtIndex:sel];
#ifdef __ppc__
    [_format setToolTip:@"DV: iMovie's format, light on the processor (about 13 GB an hour). "
                        @"MPEG-2: a DVD-compatible .mpg, needs a fast G4 or a G5."];
#else
    [_format setToolTip:@"MPEG-2: a DVD-compatible .mpg. H.264: a much smaller .mp4. DV: iMovie's format."];
#endif
    _quality = make_popup([NSArray arrayWithObject:@""], self, @selector(qualityChanged:));
    [self fillQuality];
    _folderButton = make_button(@"Movies", self, @selector(chooseFolder:), NO);

    _record = make_button(@"Record", self, @selector(toggleRecord:), NO);
    [_record setKeyEquivalent:@"r"];
    [_record setKeyEquivalentModifierMask:NSCommandKeyMask];
    _time = make_label(@"00:00:00");
    [_time setFont:[NSFont userFixedPitchFontOfSize:14]];
    [_time sizeToFit];
    _meters = [[[MeterView alloc] initWithFrame:NSMakeRect(0, 0, 90, 15)] autorelease];
    _monitor = make_button(@"Play audio", self, @selector(monitorChanged:), YES);
    [_monitor setState:[ud boolForKey:@"monitor"] ? NSOnState : NSOffState];
    _volume = [[[NSSlider alloc] initWithFrame:NSMakeRect(0, 0, 80, 18)] autorelease];
    [_volume setMinValue:0];
    [_volume setMaxValue:100];
    [_volume setIntValue:app_volume(g_app)];
    [_volume setTarget:self];
    [_volume setAction:@selector(volumeChanged:)];
    _audio = make_popup([NSArray arrayWithObjects:@"Dazzle", @"Line In", nil], self, @selector(audioChanged:));
    [_audio selectItemAtIndex:[ud integerForKey:@"audioSource"] == 1 ? 1 : 0];
    [_audio setToolTip:@"Record and play the sound from the Dazzle, or from this computer's Line In instead."];
    _stopAfter = [[[NSComboBox alloc] initWithFrame:NSMakeRect(0, 0, 120, 22)] autorelease];
    [_stopAfter setFont:[NSFont systemFontOfSize:[NSFont systemFontSize]]];
    {
        int k, saved;
        char lb[48];
        for (k = 0; k < APP_STOP_AFTERS; k++)
            [_stopAfter addItemWithObjectValue:[NSString stringWithUTF8String:app_stop_after_names[k]]];
        [_stopAfter setTarget:self];
        [_stopAfter setAction:@selector(stopAfterChanged:)];
        [_stopAfter setDelegate:self]; /* typing a time and leaving the box counts too */
        saved = [ud objectForKey:@"stopAfterMinutes"] ? (int)[ud integerForKey:@"stopAfterMinutes"]
                                                      : app_stop_after_from_index((int)[ud integerForKey:@"stopAfter"]);
        if (saved < 0 || saved > APP_STOP_AFTER_MAX)
            saved = 0;
        app_stop_after_label(saved, lb, sizeof(lb));
        [_stopAfter setStringValue:[NSString stringWithUTF8String:lb]];
        app_set_stop_after_minutes(g_app, saved);
    }
    [_stopAfter setToolTip:@"Stop the recording by itself after this long.\nPick a time, or type your own: 45, 2h, 1:30..."];
    _previewCheck = make_button(@"Preview", self, @selector(previewChanged:), YES);
    [_previewCheck setState:[ud boolForKey:@"preview"] ? NSOnState : NSOffState];
    [_previewCheck setToolTip:@"Show the picture. Off saves the computer the work of drawing it; recording and sound go on."];
    _status = make_label(@"");
    [_status setTextColor:[NSColor disabledControlTextColor]];
    [[_status cell] setLineBreakMode:NSLineBreakByTruncatingMiddle];
    [_status setAutoresizingMask:NSViewWidthSizable];

    NSArray *all = [NSArray arrayWithObjects:_input, _deint, _wide, _previewCheck, _format, _quality, _folderButton, _record, _time,
                                             _meters, _monitor, _volume, _audio, _stopAfter, _status, nil];
    for (i = 0; i < (int)[all count]; i++)
        [_bar addSubview:[all objectAtIndex:i]];
    [self updateFolderButton];
    [self updateTitle];
    [_window setFrameAutosaveName:@"DazzleRecorderWindow"];
    [_window center];
    [_window makeKeyAndOrderFront:nil];
    upd_mac_start("DazzleRecorder");
}

- (void)applicationDidFinishLaunching:(NSNotification *)note
{
    (void)note;
    NSUserDefaults *ud = [self ud];
    NSDictionary *defaults = [NSDictionary dictionaryWithObjectsAndKeys:
        [NSNumber numberWithInt:0], @"input", [NSNumber numberWithBool:YES], @"deinterlace",
        [NSNumber numberWithBool:NO], @"widescreen", [NSNumber numberWithBool:YES], @"preview", [NSNumber numberWithInt:kFormats[0]], @"format",
        [NSNumber numberWithInt:1], @"quality", [NSNumber numberWithBool:YES], @"monitor",
        [NSNumber numberWithInt:0], @"audioSource", [NSNumber numberWithBool:YES], @"rightClickSnapshot", nil];
    [ud registerDefaults:defaults];

    /* Cocoa must know threads exist before app_core's threads call back into it */
    [NSThread detachNewThreadSelector:@selector(noop:) toTarget:self withObject:nil];

    char folder[1024];
    app_default_folder(folder, sizeof(folder));
    NSString *saved = [ud stringForKey:@"folder"];
    _folder = [(saved ? saved : [NSString stringWithUTF8String:folder]) retain];

    dvc100_input_t input = [ud integerForKey:@"input"] == 1 ? DVC100_INPUT_SVIDEO : DVC100_INPUT_COMPOSITE;
    dvc100_norm_t norm = DVC100_NORM_AUTO;
    NSArray *args = [[NSProcessInfo processInfo] arguments];
    if ([args containsObject:@"--pal"]) norm = DVC100_NORM_PAL;
    if ([args containsObject:@"--ntsc"]) norm = DVC100_NORM_NTSC;
    if ([args containsObject:@"-v"]) dvc100_set_verbose(1);
    app_set_setting_int("line_in", (int)[ud integerForKey:@"audioSource"] == 1);

    [self buildMenu];
    char err[512] = "";
    g_app = app_open(input, norm, err, sizeof(err));
    if (!g_app) {
        [NSApp activateIgnoringOtherApps:YES];
        NSRunAlertPanel(@"No Dazzle capture device available", @"%@", @"Quit", nil, nil,
                        [NSString stringWithUTF8String:err]);
        [NSApp terminate:nil];
        return;
    }
    app_set_deinterlace(g_app, [ud boolForKey:@"deinterlace"]);
    app_set_widescreen(g_app, [ud boolForKey:@"widescreen"]);
    app_set_preview(g_app, [ud boolForKey:@"preview"]);
    app_set_monitor(g_app, [ud boolForKey:@"monitor"]);
    app_set_show_line21(g_app, [ud boolForKey:@"line21"]);
    app_set_captions(g_app, [ud boolForKey:@"captions"]);
    [self restorePicture];
    [self buildWindow];
    const char *problem = app_audio_problem(g_app);
    if (problem)
        [self setStatus:[NSString stringWithUTF8String:problem]];
    [NSApp activateIgnoringOtherApps:YES];

    _timer = [[NSTimer scheduledTimerWithTimeInterval:1.0 / 60 target:self selector:@selector(tick:) userInfo:nil
                                              repeats:YES] retain];
    [[NSRunLoop currentRunLoop] addTimer:_timer forMode:NSModalPanelRunLoopMode];
    [[NSRunLoop currentRunLoop] addTimer:_timer forMode:NSEventTrackingRunLoopMode];
}

- (void)noop:(id)arg
{
    (void)arg;
}

- (void)windowDidResize:(NSNotification *)note
{
    (void)note;
    [self layoutBar];
}

/* ---- controls ---- */

- (void)inputChanged:(id)sender
{
    (void)sender;
    int s = (int)[_input indexOfSelectedItem];
    app_set_input(g_app, s == 1 ? DVC100_INPUT_SVIDEO : DVC100_INPUT_COMPOSITE);
    [[self ud] setInteger:s forKey:@"input"];
    [self updateTitle];
}

- (void)line21Changed:(id)sender
{
    (void)sender;
    BOOL on = ![[self ud] boolForKey:@"line21"];
    app_set_show_line21(g_app, on);
    [[self ud] setBool:on forKey:@"line21"];
}

- (void)captionsChanged:(id)sender
{
    BOOL on = ![[self ud] boolForKey:@"captions"];
    (void)sender;
    app_set_captions(g_app, on);
    [[self ud] setBool:on forKey:@"captions"];
    if (on)
        [self showCaptionLog:nil];
}

- (void)showCaptionLog:(id)sender
{
    (void)sender;
    if (!_ccWindow) {
        NSRect fr = NSMakeRect(0, 0, 520, 320);
        NSScrollView *sv;
        _ccWindow = [[NSWindow alloc] initWithContentRect:fr
                                                styleMask:NSTitledWindowMask | NSClosableWindowMask |
                                                          NSResizableWindowMask | NSMiniaturizableWindowMask
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
        [_ccWindow setReleasedWhenClosed:NO];
        [_ccWindow setTitle:@"Caption Log"];
        sv = [[[NSScrollView alloc] initWithFrame:fr] autorelease];
        [sv setHasVerticalScroller:YES];
        [sv setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
        _ccText = [[NSTextView alloc] initWithFrame:[[sv contentView] frame]];
        [_ccText setEditable:NO];
        [_ccText setRichText:NO];
        [_ccText setFont:[NSFont userFixedPitchFontOfSize:12]];
        [_ccText setMinSize:NSMakeSize(0, 0)];
        [_ccText setMaxSize:NSMakeSize(1e7f, 1e7f)];
        [_ccText setVerticallyResizable:YES];
        [_ccText setAutoresizingMask:NSViewWidthSizable];
        [[_ccText textContainer] setWidthTracksTextView:YES];
        [sv setDocumentView:_ccText];
        [[_ccWindow contentView] addSubview:sv];
        [_ccWindow center];
    }
    [_ccWindow makeKeyAndOrderFront:nil];
}

/* from the timer: lines decoded since the last call go into the log window */
- (void)clearCaptionLog:(id)sender
{
    (void)sender;
    if (_ccText)
        [[[_ccText textStorage] mutableString] setString:@""];
}

- (void)flushCaptionLog
{
    char line[300];
    NSMutableString *add = nil;
    while (app_caption_read(g_app, &_ccCursor, line, sizeof(line))) {
        if (!add) {
            add = [NSMutableString string];
            [self showCaptionLog:nil]; /* a caption arrived with the log never opened */
        }
        [add appendFormat:@"%@  %s\n", [[NSDate date] descriptionWithCalendarFormat:@"%H:%M:%S" timeZone:nil locale:nil],
                          line];
    }
    if (add && _ccText) {
        NSTextStorage *ts = [_ccText textStorage];
        [ts replaceCharactersInRange:NSMakeRange([ts length], 0) withString:add];
        if ([ts length] > 400000)
            [ts deleteCharactersInRange:NSMakeRange(0, [ts length] - 300000)];
        [_ccText scrollRangeToVisible:NSMakeRange([ts length], 0)];
    }
}

- (void)deinterlaceChanged:(id)sender
{
    (void)sender;
    BOOL on = [_deint state] == NSOnState;
    app_set_deinterlace(g_app, on);
    [[self ud] setBool:on forKey:@"deinterlace"];
}

- (void)stopAfterChanged:(id)sender
{
    int mins = app_parse_stop_after([[_stopAfter stringValue] UTF8String]);
    char lb[48];
    (void)sender;
    if (mins < 0)
        mins = (int)[[self ud] integerForKey:@"stopAfterMinutes"]; /* not a time: keep the last one */
    app_stop_after_label(mins, lb, sizeof(lb));
    [_stopAfter setStringValue:[NSString stringWithUTF8String:lb]];
    if (g_app) /* the box can end editing while the app quits */
        app_set_stop_after_minutes(g_app, mins);
    [[self ud] setInteger:mins forKey:@"stopAfterMinutes"];
}

- (void)controlTextDidEndEditing:(NSNotification *)n
{
    if ([n object] == _stopAfter)
        [self stopAfterChanged:_stopAfter];
}

- (void)previewChanged:(id)sender
{
    (void)sender;
    BOOL on = [_previewCheck state] == NSOnState;
    app_set_preview(g_app, on);
    [[self ud] setBool:on forKey:@"preview"];
    if (!on)
        [_preview clear];
}

- (void)widescreenChanged:(id)sender
{
    (void)sender;
    BOOL on = [_wide state] == NSOnState;
    app_set_widescreen(g_app, on);
    [_preview setWidescreen:on];
    [[self ud] setBool:on forKey:@"widescreen"];
}

- (void)formatChanged:(id)sender
{
    (void)sender;
    [[self ud] setInteger:[self selectedCodec] forKey:@"format"];
    [self fillQuality];
    [self layoutBar];
}

- (void)qualityChanged:(id)sender
{
    (void)sender;
    if ([self selectedCodec] != REC_DV && [self selectedCodec] != REC_UTVIDEO)
        [[self ud] setInteger:[_quality indexOfSelectedItem] forKey:@"quality"];
}

- (void)volumeChanged:(id)sender
{
    app_set_volume(g_app, [sender intValue]);
}

- (void)monitorChanged:(id)sender
{
    (void)sender;
    BOOL on = [_monitor state] == NSOnState;
    app_set_monitor(g_app, on);
    [[self ud] setBool:on forKey:@"monitor"];
}

- (void)audioChanged:(id)sender
{
    (void)sender;
    int line = [_audio indexOfSelectedItem] == 1;
    [[self ud] setInteger:line forKey:@"audioSource"];
    app_set_audio_source(g_app, line);
    const char *problem = app_audio_problem(g_app);
    [self setStatus:problem ? [NSString stringWithUTF8String:problem] : @""];
}

- (void)chooseFolder:(id)sender
{
    (void)sender;
    if (app_is_recording(g_app))
        return;
    NSOpenPanel *p = [NSOpenPanel openPanel];
    [p setCanChooseDirectories:YES];
    [p setCanChooseFiles:NO];
    [p setPrompt:@"Choose"];
    if ([p respondsToSelector:@selector(setCanCreateDirectories:)])
        [p setCanCreateDirectories:YES];
    if ([p runModalForDirectory:_folder file:nil types:nil] != NSOKButton || [[p filenames] count] == 0)
        return;
    [_folder release];
    _folder = [[[p filenames] objectAtIndex:0] retain];
    [[self ud] setObject:_folder forKey:@"folder"];
    [self updateFolderButton];
}

- (void)revealFolder:(id)sender
{
    (void)sender;
    [[NSWorkspace sharedWorkspace] openFile:_folder];
}

- (BOOL)validateMenuItem:(NSMenuItem *)item
{
    if ([item action] == @selector(toggleRecord:))
        [item setTitle:app_is_recording(g_app) ? @"Stop Recording" : @"Start Recording"];
    if ([item action] == @selector(toggleRecord:) || [item action] == @selector(snapshot:))
        return g_app && !_finishing;
    if ([item action] == @selector(toggleRightClickSnapshot:))
        [item setState:[[self ud] boolForKey:@"rightClickSnapshot"] ? NSOnState : NSOffState];
    if ([item action] == @selector(chooseFolder:))
        return g_app && !app_is_recording(g_app);
    if ([item action] == @selector(captionsChanged:))
        [item setState:[[self ud] boolForKey:@"captions"] ? NSOnState : NSOffState];
    if ([item action] == @selector(line21Changed:)) {
        /* decoding needs line 21 in the picture: it shows as on and is locked while decoding runs */
        BOOL cc = [[self ud] boolForKey:@"captions"];
        [item setState:cc || [[self ud] boolForKey:@"line21"] ? NSOnState : NSOffState];
        return !cc;
    }
    if ([item action] == @selector(clearCaptionLog:))
        return _ccText != nil;
    return YES;
}

- (void)setControlsEnabled:(BOOL)on
{
    [_deint setEnabled:on];
    [_wide setEnabled:on];
    [_format setEnabled:on];
    [_folderButton setEnabled:on];
    [_audio setEnabled:on];
    [_quality setEnabled:on && [self selectedCodec] != REC_DV && [self selectedCodec] != REC_UTVIDEO];
}

/* ---- recording ---- */

- (void)toggleRecord:(id)sender
{
    (void)sender;
    if (_finishing)
        return;
    if (app_is_recording(g_app)) {
        _finishing = YES;
        [_record setEnabled:NO];
        [_record setTitle:@"Finishing..."];
        [self setStatus:@"Finishing the file..."];
        app_record_stop(g_app, rec_done, self);
        return;
    }
    char path[1024], err[512] = "";
    int codec = [self selectedCodec];
    if (app_record_start_codec(g_app, [_folder fileSystemRepresentation], codec, (int)[_quality indexOfSelectedItem],
                               [_deint state] == NSOnState, path, sizeof(path), err, sizeof(err))) {
        NSRunAlertPanel(@"Cannot start recording", @"%@", @"OK", nil, nil, [NSString stringWithUTF8String:err]);
        return;
    }
    [_record setTitle:@"Stop"];
    [self setControlsEnabled:NO];
    [self setStatus:[NSString stringWithFormat:@"Recording %@ to %@", format_name(codec),
                                               [[NSString stringWithUTF8String:path] lastPathComponent]]];
    [self layoutBar];
}

- (void)recordingDone:(NSDictionary *)info
{
    _finishing = NO;
    [_record setEnabled:YES];
    [_record setTitle:@"Record"];
    [self setControlsEnabled:YES];
    NSString *path = [info objectForKey:@"path"];
    if ([[info objectForKey:@"ok"] boolValue]) {
        [self setStatus:[@"Saved " stringByAppendingString:[path lastPathComponent]]];
        [[NSWorkspace sharedWorkspace] selectFile:path inFileViewerRootedAtPath:@""];
    } else {
        [self setStatus:@"Recording failed (ffmpeg error), see Console for details"];
    }
    [self layoutBar];
}

static void rec_done(void *user, int ok, const char *path)
{
    NSAutoreleasePool *pool = [[NSAutoreleasePool alloc] init];
    NSDictionary *info = [NSDictionary dictionaryWithObjectsAndKeys:[NSNumber numberWithBool:ok != 0], @"ok",
                                                                    [NSString stringWithUTF8String:path], @"path", nil];
    [(Controller *)user performSelectorOnMainThread:@selector(recordingDone:) withObject:info waitUntilDone:NO];
    [pool release];
}

- (void)toggleRightClickSnapshot:(id)sender
{
    (void)sender;
    [[self ud] setBool:![[self ud] boolForKey:@"rightClickSnapshot"] forKey:@"rightClickSnapshot"];
}

- (void)snapshot:(id)sender
{
    (void)sender;
    char path[1024], err[512] = "";
    if (app_snapshot(g_app, [_folder fileSystemRepresentation], path, sizeof(path), err, sizeof(err)))
        [self setStatus:[NSString stringWithUTF8String:err]];
    else
        [self setStatus:[@"Saved " stringByAppendingString:[[NSString stringWithUTF8String:path] lastPathComponent]]];
}

/* ---- timer: the picture every refresh, meters and clock a few times a second ---- */

- (void)tick:(NSTimer *)t
{
    (void)t;
    if (!g_app)
        return;
    [_preview poll];
    if (++_ticks % 3)
        return;
    [self flushCaptionLog];
    if (!_finishing && app_stop_after_due(g_app))
        [self toggleRecord:nil]; /* "Stop after" */
    double db[2];
    app_peaks(g_app, db);
    int c;
    for (c = 0; c < 2; c++) {
        double v = db[c] + 60; /* -60..0 dBFS -> 0..60 */
        _level[c] = v > _level[c] - 1.5 ? v : _level[c] - 1.5;
    }
    [_meters setLeft:(float)(_level[0] / 60) right:(float)(_level[1] / 60)];
    int s = (int)app_record_seconds(g_app);
    [_time setStringValue:[NSString stringWithFormat:@"%02d:%02d:%02d", s / 3600, s / 60 % 60, s % 60]];
}

/* ---- quitting ---- */

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app
{
    (void)app;
    if (!g_app || !app_is_recording(g_app))
        return NSTerminateNow;
    if (NSRunAlertPanel(@"A recording is in progress", @"Stop the recording and quit?", @"Stop and Quit", @"Cancel",
                        nil) != NSAlertDefaultReturn)
        return NSTerminateCancel;
    return NSTerminateNow;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app
{
    (void)app;
    return YES;
}

- (void)applicationWillTerminate:(NSNotification *)note
{
    (void)note;
    [_timer invalidate];
    app_close(g_app); /* finishes a recording still in progress */
    g_app = NULL;
}
@end

#include "crashreport.h"

int main(int argc, const char **argv)
{
    crash_report_init();
    (void)argc, (void)argv;
    NSAutoreleasePool *pool = [[NSAutoreleasePool alloc] init];
    [NSApplication sharedApplication];
    Controller *c = [[Controller alloc] init];
    [NSApp setDelegate:c];
    [NSApp run];
    [pool release];
    return 0;
}
