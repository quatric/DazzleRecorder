/*
 * DazzleRecorder for Windows: live preview and MPEG-2 recording, plain
 * Win32 so it runs on any Windows 8.1+ PC (x64, x86, ARM64) without a runtime.
 *
 * The control bar under the preview selects the input, deinterlacing,
 * recording quality and folder, and starts/stops recording to a
 * DVD-compatible MPEG-2 program stream (.mpg).
 */
#define COBJMACROS
#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_core.h"
#include "upscale.h"
#include "updater.h"

enum {
    ID_INPUT = 100,
    ID_DEINT,
    ID_WIDE,
    ID_PREVIEW,
    ID_QUALITY,
    ID_FOLDER,
    ID_RECORD,
    ID_MONITOR,
    ID_VOLUME,
    ID_LINEIN,
    ID_TIME,
    ID_STATUS,
    ID_METER_L,
    ID_METER_R,
    ID_LBL_INPUT,
    ID_LBL_QUALITY,
    ID_LBL_SAVE,
    ID_LBL_L,
    ID_LBL_R,
    ID_LBL_STOP,
    ID_STOPAFTER,
    IDM_RECORD = 200,
    IDM_LINE21,
    IDM_CAPTIONS,
    IDM_CCLOG,
    IDM_CCCLEAR,
    IDM_PICTURE,
    IDM_SNAPSHOT,
    IDM_RCLICK_SNAP,
    IDM_CHOOSE_FOLDER,
    IDM_OPEN_FOLDER,
    IDM_EXIT,
    IDM_FULLSCREEN,
    IDM_ESCAPE,
    TIMER_FRAME = 1,
    TIMER_UI = 2,
    WM_APP_RECDONE = WM_APP + 1,
    IDM_UPSCALE /* one id per choice, from here */
};

static struct {
    HINSTANCE inst;
    HWND wnd, preview;
    HWND input, deint, wide, previewchk, quality, folder_btn, record, monitor, volume, linein, time, status, meter[2];
    HWND labels[6];
    HWND stopafter;
    HWND cclog, cclog_edit;
    uint64_t cc_cursor;
    HFONT font, time_font, badge_font;
    HBRUSH bar_brush;
    HMENU menu, upscale_menu;
    int dpi;
    app_t *app;
    uint32_t *frame;
    uint64_t seq;
    int w, h;
    char folder[1024];
    int finishing;
    double level[2];
    int fullscreen;
    WINDOWPLACEMENT placement;
} G;

static int S(int v)
{
    return MulDiv(v, G.dpi, 96);
}

static void utf8_to_w(const char *s, wchar_t *w, int len)
{
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, w, len)) w[0] = 0;
}

static void w_to_utf8(const wchar_t *w, char *s, int len)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, s, len, NULL, NULL)) s[0] = 0;
}

static void set_text(HWND h, const char *utf8)
{
    wchar_t w[1200];
    utf8_to_w(utf8, w, 1200);
    SetWindowTextW(h, w);
}

static void set_status(const char *s)
{
    set_text(G.status, s ? s : "");
}

static const char *base_name(const char *path)
{
    const char *b = path;
    for (const char *p = path; *p; p++)
        if (*p == '\\' || *p == '/') b = p + 1;
    return b;
}

static void update_title(void)
{
    char t[160];
    int sv = (int)SendMessageW(G.input, CB_GETCURSEL, 0, 0) == 1;
    snprintf(t, sizeof(t), APP_NAME " \xe2\x80\x94 %s %s", sv ? "S-Video" : "Composite",
             app_is_pal(G.app) ? "PAL 720\xc3\x97"
                                 "576"
                               : "NTSC 720\xc3\x97"
                                 "480");
    set_text(G.wnd, t);
}

static void update_folder_button(void)
{
    char label[300];
    snprintf(label, sizeof(label), "\xf0\x9f\x93\x81 %s", base_name(G.folder)[0] ? base_name(G.folder) : G.folder);
    set_text(G.folder_btn, label);
}

/* ---- preview ---- */

static int app_widescreen_on; /* mirrors the Widescreen checkbox for the paint code */
static int preview_on = 1;    /* and the Preview one */

static RECT picture_rect(RECT c)
{
    int cw = c.right - c.left, ch = c.bottom - c.top;
    int wide = G.app && app_widescreen_on;
    int w = cw, h = wide ? cw * 9 / 16 : cw * 3 / 4;
    if (h > ch) {
        h = ch;
        w = wide ? ch * 16 / 9 : ch * 4 / 3;
    }
    RECT r = {c.left + (cw - w) / 2, c.top + (ch - h) / 2, 0, 0};
    r.right = r.left + w;
    r.bottom = r.top + h;
    return r;
}

static LRESULT CALLBACK preview_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_LBUTTONDBLCLK:
        SendMessageW(G.wnd, WM_COMMAND, IDM_FULLSCREEN, 0);
        return 0;
    case WM_RBUTTONUP:
        if (app_setting_int("right_click_snapshot", 1)) SendMessageW(G.wnd, WM_COMMAND, IDM_SNAPSHOT, 0);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT c, r;
        GetClientRect(h, &c);
        r = picture_rect(c);
        /* black bars around the 4:3 picture */
        HBRUSH black = GetStockObject(BLACK_BRUSH);
        RECT bars[4] = {{c.left, c.top, c.right, r.top},
                        {c.left, r.bottom, c.right, c.bottom},
                        {c.left, r.top, r.left, r.bottom},
                        {r.right, r.top, c.right, r.bottom}};
        for (int i = 0; i < 4; i++)
            FillRect(dc, &bars[i], black);
        /* 720 BT.601 samples span a 4:3 picture, so stretch into the 4:3 rect */
        BITMAPINFO bi = {0};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = G.w;
        bi.bmiHeader.biHeight = -G.h; /* top-down */
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, NULL);
        if (!preview_on) {
            FillRect(dc, &r, black);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(180, 180, 180));
            DrawTextW(dc, L"Preview off", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else
            StretchDIBits(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, 0, 0, G.w, G.h, G.frame, &bi,
                          DIB_RGB_COLORS, SRCCOPY);
        if (G.app && app_is_recording(G.app)) {
            wchar_t badge[64];
            int s = (int)app_record_seconds(G.app);
            swprintf(badge, 64, L" \x25CF REC %02d:%02d:%02d ", s / 3600, s / 60 % 60, s % 60);
            HFONT old = SelectObject(dc, G.badge_font);
            RECT tr = {0, 0, 0, 0};
            DrawTextW(dc, badge, -1, &tr, DT_CALCRECT | DT_SINGLELINE);
            RECT br = {r.left + S(10), r.top + S(10), r.left + S(10) + tr.right + S(8), r.top + S(10) + S(22)};
            HBRUSH red = CreateSolidBrush(RGB(204, 13, 13));
            FillRect(dc, &br, red);
            DeleteObject(red);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            DrawTextW(dc, badge, -1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(dc, old);
        }
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ---- meters (owner drawn statics) ---- */

static void draw_meter(DRAWITEMSTRUCT *d)
{
    int c = d->CtlID == ID_METER_R;
    RECT r = d->rcItem;
    HBRUSH bg = CreateSolidBrush(RGB(60, 60, 60));
    FillRect(d->hDC, &r, bg);
    DeleteObject(bg);
    double v = G.level[c] / 60.0; /* dBFS + 60 */
    int w = (int)((r.right - r.left) * v);
    COLORREF col = G.level[c] > 57 ? RGB(230, 50, 40) : G.level[c] > 48 ? RGB(240, 200, 40) : RGB(60, 200, 80);
    RECT f = {r.left, r.top, r.left + w, r.bottom};
    HBRUSH b = CreateSolidBrush(col);
    FillRect(d->hDC, &f, b);
    DeleteObject(b);
}

/* ---- layout ---- */

#define BAR_H 78

static void layout(void)
{
    RECT c;
    GetClientRect(G.wnd, &c);
    if (G.fullscreen) {
        MoveWindow(G.preview, 0, 0, c.right, c.bottom, TRUE);
        return;
    }
    int bar = S(BAR_H), y1 = c.bottom - bar + S(10), y2 = c.bottom - bar + S(46);
    MoveWindow(G.preview, 0, 0, c.right, c.bottom - bar, TRUE);
    int x = S(12), lh = S(20), ch = S(24);
    struct {
        HWND h;
        int w, dy, hh;
    } row1[] = {
        {G.labels[0], 40, 3, 20}, {G.input, 110, 0, 200},    {G.deint, 100, 2, 20},
        {G.wide, 100, 2, 20},     {G.previewchk, 80, 2, 20}, {G.labels[1], 52, 3, 20},
        {G.quality, 210, 0, 200}, {G.labels[2], 56, 3, 20},  {G.folder_btn, 220, -1, 26},
    };
    for (size_t i = 0; i < sizeof(row1) / sizeof(row1[0]); i++) {
        MoveWindow(row1[i].h, x, y1 + S(row1[i].dy), S(row1[i].w), S(row1[i].hh), TRUE);
        x += S(row1[i].w) + S(i == 1 || i == 4 || i == 6 ? 16 : 6);
    }
    x = S(12);
    MoveWindow(G.record, x, y2, S(110), S(28), TRUE);
    x += S(110 + 16);
    MoveWindow(G.time, x, y2 + S(3), S(84), lh + S(2), TRUE);
    x += S(84 + 12);
    MoveWindow(G.labels[3], x, y2, S(12), S(14), TRUE);
    MoveWindow(G.meter[0], x + S(14), y2 + S(4), S(100), S(8), TRUE);
    MoveWindow(G.labels[4], x, y2 + S(14), S(12), S(14), TRUE);
    MoveWindow(G.meter[1], x + S(14), y2 + S(18), S(100), S(8), TRUE);
    x += S(14 + 100 + 16);
    MoveWindow(G.monitor, x, y2 + S(4), S(100), lh, TRUE);
    x += S(100 + 4);
    MoveWindow(G.volume, x, y2 + S(2), S(90), S(24), TRUE);
    x += S(90 + 12);
    MoveWindow(G.linein, x, y2 + S(4), S(130), lh, TRUE);
    x += S(130 + 12);
    MoveWindow(G.labels[5], x, y2 + S(6), S(62), lh, TRUE);
    x += S(62 + 4);
    MoveWindow(G.stopafter, x, y2 + S(2), S(116), S(200), TRUE);
    x += S(116 + 12);
    MoveWindow(G.status, x, y2 + S(6), c.right - x - S(12), lh, TRUE);
    (void)ch;
}

static HWND make(const wchar_t *cls, const wchar_t *text, DWORD style, int id)
{
    HWND h = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, G.wnd, (HMENU)(INT_PTR)id,
                             G.inst, NULL);
    SendMessageW(h, WM_SETFONT, (WPARAM)G.font, TRUE);
    return h;
}

static void build_controls(void)
{
    G.preview =
        CreateWindowExW(0, L"DazzlePreview", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, G.wnd, NULL, G.inst, NULL);
    G.labels[0] = make(L"STATIC", L"Input", 0, ID_LBL_INPUT);
    G.input = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, ID_INPUT);
    SendMessageW(G.input, CB_ADDSTRING, 0, (LPARAM)L"Composite");
    SendMessageW(G.input, CB_ADDSTRING, 0, (LPARAM)L"S-Video");
    G.deint = make(L"BUTTON", L"Deinterlace", BS_AUTOCHECKBOX | WS_TABSTOP, ID_DEINT);
    G.wide = make(L"BUTTON", L"Widescreen", BS_AUTOCHECKBOX | WS_TABSTOP, ID_WIDE);
    G.previewchk = make(L"BUTTON", L"Preview", BS_AUTOCHECKBOX | WS_TABSTOP, ID_PREVIEW);
    G.labels[1] = make(L"STATIC", L"Quality", 0, ID_LBL_QUALITY);
    G.quality = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, ID_QUALITY);
    for (int i = 0; i < APP_QUALITIES; i++) {
        wchar_t wq[64];
        MultiByteToWideChar(CP_UTF8, 0, app_quality_names[i], -1, wq, 64);
        SendMessageW(G.quality, CB_ADDSTRING, 0, (LPARAM)wq);
    }
    G.labels[2] = make(L"STATIC", L"Save to", 0, ID_LBL_SAVE);
    G.folder_btn = make(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, ID_FOLDER);

    G.record = make(L"BUTTON", L"\x25CF  Record", BS_PUSHBUTTON | WS_TABSTOP, ID_RECORD);
    G.time = make(L"STATIC", L"00:00:00", 0, ID_TIME);
    SendMessageW(G.time, WM_SETFONT, (WPARAM)G.time_font, TRUE);
    G.labels[3] = make(L"STATIC", L"L", 0, ID_LBL_L);
    G.meter[0] = make(L"STATIC", L"", SS_OWNERDRAW, ID_METER_L);
    G.labels[4] = make(L"STATIC", L"R", 0, ID_LBL_R);
    G.meter[1] = make(L"STATIC", L"", SS_OWNERDRAW, ID_METER_R);
    G.monitor = make(L"BUTTON", L"Play audio", BS_AUTOCHECKBOX | WS_TABSTOP, ID_MONITOR);
    G.volume = make(TRACKBAR_CLASSW, L"", TBS_NOTICKS | WS_TABSTOP, ID_VOLUME);
    SendMessageW(G.volume, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
    SendMessageW(G.volume, TBM_SETPAGESIZE, 0, 10);
    G.linein = make(L"BUTTON", L"Line In (not Dazzle)", BS_AUTOCHECKBOX | WS_TABSTOP, ID_LINEIN);
    G.labels[5] = make(L"STATIC", L"Stop after", 0, ID_LBL_STOP);
    G.stopafter = make(L"COMBOBOX", L"", CBS_DROPDOWN | CBS_AUTOHSCROLL | WS_TABSTOP, ID_STOPAFTER);
    for (int i = 0; i < APP_STOP_AFTERS; i++) {
        wchar_t wn[32];
        MultiByteToWideChar(CP_UTF8, 0, app_stop_after_names[i], -1, wn, 32);
        SendMessageW(G.stopafter, CB_ADDSTRING, 0, (LPARAM)wn);
    }
    G.status = make(L"STATIC", L"", SS_ENDELLIPSIS | SS_NOPREFIX, ID_STATUS);
}

/* ---- picture adjustments: a small window of sliders (a Windows menu cannot hold them) ---- */

static HWND pic_wnd, pic_track[5];
static const wchar_t *const pic_names[5] = {L"Brightness", L"Contrast", L"Hue", L"Saturation", L"Sharpness"};

static void pic_sync(void)
{
    for (int i = 0; i < 5; i++)
        SendMessageW(pic_track[i], TBM_SETPOS, TRUE, app_get_picture(G.app, i));
}

static void pic_save(int i, int v)
{
    char k[16];
    snprintf(k, sizeof(k), "picture%d", i);
    app_set_setting_int(k, v);
}

static LRESULT CALLBACK pic_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_HSCROLL:
        for (int i = 0; i < 5; i++)
            if ((HWND)lp == pic_track[i]) {
                int v = (int)SendMessageW(pic_track[i], TBM_GETPOS, 0, 0);
                app_set_picture(G.app, i, v);
                pic_save(i, v);
            }
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            for (int i = 0; i < 5; i++) {
                app_set_picture(G.app, i, -1);
                pic_save(i, -1);
            }
            pic_sync();
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        pic_wnd = NULL;
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void show_picture(void)
{
    if (pic_wnd) {
        SetForegroundWindow(pic_wnd);
        return;
    }
    HINSTANCE inst = GetModuleHandleW(NULL);
    RECT r = {0, 0, S(360), S(5 * 34 + 50)};
    AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU, FALSE);
    pic_wnd = CreateWindowExW(WS_EX_TOOLWINDOW, L"DazzlePicture", L"Picture Adjustments",
                              WS_CAPTION | WS_SYSMENU | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                              r.bottom - r.top, G.wnd, NULL, inst, NULL);
    for (int i = 0; i < 5; i++) {
        HWND l = CreateWindowExW(0, L"STATIC", pic_names[i], WS_CHILD | WS_VISIBLE, S(10), S(12 + 34 * i), S(80), S(20),
                                 pic_wnd, NULL, inst, NULL);
        pic_track[i] = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_NOTICKS, S(95),
                                       S(8 + 34 * i), S(255), S(28), pic_wnd, NULL, inst, NULL);
        SendMessageW(pic_track[i], TBM_SETRANGE, TRUE, MAKELPARAM(0, 255));
        SendMessageW(pic_track[i], TBM_SETPAGESIZE, 0, 16);
        SendMessageW(l, WM_SETFONT, (WPARAM)G.font, TRUE);
    }
    HWND b = CreateWindowExW(0, L"BUTTON", L"Reset", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, S(270),
                             S(5 * 34 + 12), S(80), S(26), pic_wnd, (HMENU)IDOK, inst, NULL);
    SendMessageW(b, WM_SETFONT, (WPARAM)G.font, TRUE);
    pic_sync();
}

static void sync_upscale_menu(void)
{
    char spec[32];
    wchar_t wt[64] = L"Custom size...";
    app_setting_str("upscale", spec, sizeof(spec), "");
    int choice = upscale_choice(spec);
    if (choice == UPSCALE_CUSTOM) swprintf(wt, 64, L"Custom (%hs)...", spec);
    ModifyMenuW(G.upscale_menu, IDM_UPSCALE + UPSCALE_CUSTOM, MF_BYCOMMAND | MF_STRING, IDM_UPSCALE + UPSCALE_CUSTOM,
                wt);
    CheckMenuRadioItem(G.upscale_menu, IDM_UPSCALE, IDM_UPSCALE + UPSCALE_CUSTOM, IDM_UPSCALE + choice, MF_BYCOMMAND);
}

static void build_menu(void)
{
    HMENU file = CreatePopupMenu(), view = CreatePopupMenu();
    AppendMenuW(file, MF_STRING, IDM_RECORD, L"&Start Recording\tCtrl+R");
    AppendMenuW(file, MF_STRING, IDM_SNAPSHOT, L"Save &Snapshot\tCtrl+S");
    AppendMenuW(file, MF_SEPARATOR, 0, NULL);
    AppendMenuW(file, MF_STRING, IDM_CHOOSE_FOLDER, L"Choose Recording &Folder\x2026");
    AppendMenuW(file, MF_STRING, IDM_OPEN_FOLDER, L"&Open Recordings Folder");
    G.upscale_menu = CreatePopupMenu();
    for (int i = 0; i < UPSCALE_CHOICES; i++) {
        wchar_t wn[64];
        MultiByteToWideChar(CP_UTF8, 0, upscale_choice_names[i], -1, wn, 64);
        AppendMenuW(G.upscale_menu, MF_STRING, IDM_UPSCALE + i, wn);
    }
    AppendMenuW(file, MF_POPUP, (UINT_PTR)G.upscale_menu, L"&Upscale H.264 Recordings");
    AppendMenuW(file, MF_SEPARATOR, 0, NULL);
    AppendMenuW(file, MF_STRING, IDM_EXIT, L"E&xit");
    AppendMenuW(view, MF_STRING, IDM_FULLSCREEN, L"&Full Screen\tF11");
    AppendMenuW(view, MF_STRING | (app_setting_int("right_click_snapshot", 1) ? MF_CHECKED : 0), IDM_RCLICK_SNAP,
                L"&Right-Click Saves Snapshot");
    HMENU adv = CreatePopupMenu();
    AppendMenuW(adv, MF_STRING, IDM_LINE21, L"Show Line &21");
    AppendMenuW(adv, MF_STRING, IDM_CAPTIONS, L"&Decode Captions");
    AppendMenuW(adv, MF_SEPARATOR, 0, NULL);
    AppendMenuW(adv, MF_STRING, IDM_CCLOG, L"Show Caption &Log");
    AppendMenuW(adv, MF_STRING, IDM_CCCLEAR, L"&Clear Caption Log");
    AppendMenuW(adv, MF_SEPARATOR, 0, NULL);
    AppendMenuW(adv, MF_STRING, IDM_PICTURE, L"&Picture Adjustments\x2026");
    G.menu = CreateMenu();
    AppendMenuW(G.menu, MF_POPUP, (UINT_PTR)file, L"&File");
    AppendMenuW(G.menu, MF_POPUP, (UINT_PTR)view, L"&View");
    AppendMenuW(G.menu, MF_POPUP, (UINT_PTR)adv, L"&Advanced");
    SetMenu(G.wnd, G.menu);
    sync_upscale_menu();
}

/* the Advanced menu's ticks; decoding needs line 21, so that one shows as on and is locked while decoding runs */
static void sync_advanced_menu(void)
{
    int l21 = app_setting_int("line21", 0), cc = app_setting_int("captions", 0);
    CheckMenuItem(G.menu, IDM_LINE21, MF_BYCOMMAND | (l21 || cc ? MF_CHECKED : MF_UNCHECKED));
    EnableMenuItem(G.menu, IDM_LINE21, MF_BYCOMMAND | (cc ? MF_GRAYED : MF_ENABLED));
    CheckMenuItem(G.menu, IDM_CAPTIONS, MF_BYCOMMAND | (cc ? MF_CHECKED : MF_UNCHECKED));
}

/* ---- actions ---- */

static void choose_folder(void)
{
    static const GUID clsid = {0xdc1c5a9c, 0xe88a, 0x4dde, {0xa5, 0xa1, 0x60, 0xf8, 0x2a, 0x20, 0xae, 0xf7}};
    static const GUID iid = {0xd57c7288, 0xd4ad, 0x4768, {0xbe, 0x02, 0x9d, 0x96, 0x95, 0x32, 0xd9, 0x60}};
    static const GUID iid_item = {0x43826d1e, 0xe718, 0x42ee, {0xbc, 0x55, 0xa1, 0xe2, 0x61, 0xc3, 0x7b, 0xfe}};
    IFileOpenDialog *dlg = NULL;
    if (FAILED(CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &iid, (void **)&dlg))) {
        /* Windows XP has no IFileOpenDialog: the classic folder browser instead */
        wchar_t path[MAX_PATH] = L"";
        BROWSEINFOW bi = {.hwndOwner = G.wnd,
                          .lpszTitle = L"Choose the recording folder",
                          .ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE};
        PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
        if (pidl) {
            if (SHGetPathFromIDListW(pidl, path)) {
                w_to_utf8(path, G.folder, sizeof(G.folder));
                app_set_setting_str("folder", G.folder);
                update_folder_button();
            }
            CoTaskMemFree(pidl);
        }
        return;
    }
    DWORD opts = 0;
    IFileOpenDialog_GetOptions(dlg, &opts);
    IFileOpenDialog_SetOptions(dlg, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    IFileOpenDialog_SetTitle(dlg, L"Choose the recording folder");
    wchar_t wf[1024];
    IShellItem *start = NULL;
    utf8_to_w(G.folder, wf, 1024);
    typedef HRESULT(WINAPI * fromname_t)(PCWSTR, IBindCtx *, REFIID, void **);
    fromname_t fromname =
        (fromname_t)(void *)GetProcAddress(GetModuleHandleW(L"shell32.dll"), "SHCreateItemFromParsingName");
    if (fromname && SUCCEEDED(fromname(wf, NULL, &iid_item, (void **)&start))) {
        IFileOpenDialog_SetFolder(dlg, start);
        IShellItem_Release(start);
    }
    if (SUCCEEDED(IFileOpenDialog_Show(dlg, G.wnd))) {
        IShellItem *item = NULL;
        if (SUCCEEDED(IFileOpenDialog_GetResult(dlg, &item))) {
            PWSTR p = NULL;
            if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &p))) {
                w_to_utf8(p, G.folder, sizeof(G.folder));
                CoTaskMemFree(p);
                app_set_setting_str("folder", G.folder);
                update_folder_button();
            }
            IShellItem_Release(item);
        }
    }
    IFileOpenDialog_Release(dlg);
}

static void open_folder(void)
{
    wchar_t w[1024];
    utf8_to_w(G.folder, w, 1024);
    ShellExecuteW(G.wnd, L"open", w, NULL, NULL, SW_SHOWNORMAL);
}

static void reveal_file(const char *path)
{
    wchar_t w[1024];
    utf8_to_w(path, w, 1024);
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(w);
    if (pidl) {
        SHOpenFolderAndSelectItems(pidl, 0, NULL, 0);
        ILFree(pidl);
    }
}

static void set_recording_ui(int recording)
{
    SetWindowTextW(G.record, recording ? L"\x25A0  Stop" : L"\x25CF  Record");
    EnableWindow(G.deint, !recording);
    EnableWindow(G.wide, !recording);
    EnableWindow(G.linein, !recording);
    EnableWindow(G.quality, !recording);
    EnableWindow(G.folder_btn, !recording);
    for (int i = 0; i < UPSCALE_CHOICES; i++)
        EnableMenuItem(G.upscale_menu, IDM_UPSCALE + i, MF_BYCOMMAND | (recording ? MF_GRAYED : MF_ENABLED));
    ModifyMenuW(G.menu, IDM_RECORD, MF_BYCOMMAND | MF_STRING, IDM_RECORD,
                recording ? L"&Stop Recording\tCtrl+R" : L"&Start Recording\tCtrl+R");
}

static void rec_done(void *user, int ok, const char *path)
{
    (void)user;
    size_t n = strlen(path) + 1;
    char *copy = malloc(n);
    if (copy) memcpy(copy, path, n);
    PostMessageW(G.wnd, WM_APP_RECDONE, (WPARAM)ok, (LPARAM)copy);
}

static void toggle_record(void)
{
    if (G.finishing) return;
    if (app_is_recording(G.app)) {
        G.finishing = 1;
        EnableWindow(G.record, FALSE);
        SetWindowTextW(G.record, L"Finishing\x2026");
        set_status("Finishing the file\xe2\x80\xa6");
        app_record_stop(G.app, rec_done, NULL);
        return;
    }
    char path[1100], err[300], msg[1300];
    int deint = SendMessageW(G.deint, BM_GETCHECK, 0, 0) == BST_CHECKED;
    int q = (int)SendMessageW(G.quality, CB_GETCURSEL, 0, 0);
    if (app_record_start(G.app, G.folder, q, deint, path, sizeof(path), err, sizeof(err))) {
        wchar_t w[300];
        utf8_to_w(err, w, 300);
        MessageBoxW(G.wnd, w, L"Cannot start recording", MB_ICONWARNING);
        return;
    }
    set_recording_ui(1);
    const char *fmt = q == 14 || q == 16 ? "lossless" : q >= 3 ? "H.264" : "MPEG-2";
    char spec[32];
    app_setting_str("upscale", spec, sizeof(spec), "");
    if (q >= 3 && q != 14 && q != 16 && upscale_choice(spec))
        snprintf(msg, sizeof(msg), "Recording %s H.264 to %s", spec, base_name(path));
    else
        snprintf(msg, sizeof(msg), "Recording %s %s to %s", deint ? "deinterlaced" : "interlaced", fmt,
                 base_name(path));
    set_status(msg);
}

static void snapshot(void)
{
    char path[1100], err[300], msg[1300];
    if (app_snapshot(G.app, G.folder, path, sizeof(path), err, sizeof(err)))
        set_status(err);
    else {
        snprintf(msg, sizeof(msg), "Saved %s", base_name(path));
        set_status(msg);
    }
}

static void toggle_fullscreen(void)
{
    DWORD style = (DWORD)GetWindowLongW(G.wnd, GWL_STYLE);
    HWND bar[] = {G.input,     G.deint,     G.wide,      G.previewchk, G.quality,   G.folder_btn, G.record,
                  G.monitor,   G.volume,    G.linein,    G.time,       G.status,    G.meter[0],   G.meter[1],
                  G.labels[0], G.labels[1], G.labels[2], G.labels[3],  G.labels[4], G.labels[5],  G.stopafter};
    G.fullscreen = !G.fullscreen;
    for (size_t i = 0; i < sizeof(bar) / sizeof(bar[0]); i++)
        ShowWindow(bar[i], G.fullscreen ? SW_HIDE : SW_SHOW);
    if (G.fullscreen) {
        MONITORINFO mi = {sizeof(mi)};
        G.placement.length = sizeof(G.placement);
        GetWindowPlacement(G.wnd, &G.placement);
        GetMonitorInfoW(MonitorFromWindow(G.wnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetMenu(G.wnd, NULL);
        SetWindowLongW(G.wnd, GWL_STYLE, (LONG)(style & ~WS_OVERLAPPEDWINDOW));
        SetWindowPos(G.wnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        SetWindowLongW(G.wnd, GWL_STYLE, (LONG)(style | WS_OVERLAPPEDWINDOW));
        SetMenu(G.wnd, G.menu);
        SetWindowPlacement(G.wnd, &G.placement);
        SetWindowPos(G.wnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    layout();
}

/* ---- the caption log: a window of its own with a read-only text box ---- */

static LRESULT CALLBACK cclog_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        if (G.cclog_edit) MoveWindow(G.cclog_edit, 0, 0, LOWORD(lp), HIWORD(lp), TRUE);
        return 0;
    case WM_CLOSE:
        ShowWindow(h, SW_HIDE); /* the log keeps filling; Caption Log shows it again */
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void show_cclog(void)
{
    if (!G.cclog) {
        WNDCLASSEXW wc = {sizeof(wc)};
        wc.lpfnWndProc = cclog_proc;
        wc.hInstance = G.inst;
        wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = L"DazzleCaptionLog";
        RegisterClassExW(&wc);
        G.cclog = CreateWindowExW(0, L"DazzleCaptionLog", L"Caption Log", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                  CW_USEDEFAULT, S(560), S(340), G.wnd, NULL, G.inst, NULL);
        G.cclog_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                       WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                       0, 0, 10, 10, G.cclog, NULL, G.inst, NULL);
        SendMessageW(G.cclog_edit, WM_SETFONT, (WPARAM)GetStockObject(ANSI_FIXED_FONT), TRUE);
        SendMessageW(G.cclog_edit, EM_SETLIMITTEXT, 0, 0);
        RECT c;
        GetClientRect(G.cclog, &c);
        MoveWindow(G.cclog_edit, 0, 0, c.right, c.bottom, TRUE);
    }
    ShowWindow(G.cclog, SW_SHOWNORMAL);
    SetForegroundWindow(G.cclog);
}

/* lines decoded since the last call go to the end of the log */
static void flush_cclog(void)
{
    char line[300];
    int any = 0;
    while (app_caption_read(G.app, &G.cc_cursor, line, sizeof(line))) {
        if (!G.cclog) show_cclog(); /* a caption arrived with the log never opened */
        SYSTEMTIME t;
        GetLocalTime(&t);
        char full[340];
        snprintf(full, sizeof(full), "%02d:%02d:%02d  %s\r\n", t.wHour, t.wMinute, t.wSecond, line);
        wchar_t w[360];
        utf8_to_w(full, w, 360);
        int len = GetWindowTextLengthW(G.cclog_edit);
        if (len > 80000) { /* keep the box small: drop the oldest quarter */
            SendMessageW(G.cclog_edit, EM_SETSEL, 0, 20000);
            SendMessageW(G.cclog_edit, EM_REPLACESEL, FALSE, (LPARAM)L"");
            len = GetWindowTextLengthW(G.cclog_edit);
        }
        SendMessageW(G.cclog_edit, EM_SETSEL, (WPARAM)len, (LPARAM)len);
        SendMessageW(G.cclog_edit, EM_REPLACESEL, FALSE, (LPARAM)w);
        any = 1;
    }
    if (any) SendMessageW(G.cclog_edit, EM_SCROLLCARET, 0, 0);
}

static void tick_ui(void)
{
    flush_cclog();
    double db[2];
    app_peaks(G.app, db);
    for (int c = 0; c < 2; c++) {
        double v = db[c] + 60, decayed = G.level[c] - 1.5;
        G.level[c] = v > decayed ? v : decayed < 0 ? 0 : decayed;
        InvalidateRect(G.meter[c], NULL, FALSE);
    }
    if (app_is_recording(G.app)) {
        int s = (int)app_record_seconds(G.app);
        char t[32];
        snprintf(t, sizeof(t), "%02d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
        set_text(G.time, t);
        if (!G.finishing && app_stop_after_due(G.app)) toggle_record(); /* "Stop after" */
    } else if (!G.finishing) {
        set_text(G.time, "00:00:00");
    }
}

/* ---- main window ---- */

/* "Stop after": a preset or a time typed into the box (45, 2h, 1:30...), in minutes. */
static void stop_after_set(int mins, int show)
{
    app_set_stop_after_minutes(G.app, mins);
    app_set_setting_int("stop_after_min", mins);
    if (show) {
        char lb[48];
        wchar_t wl[48];
        app_stop_after_label(mins, lb, sizeof(lb));
        MultiByteToWideChar(CP_UTF8, 0, lb, -1, wl, 48);
        SetWindowTextW(G.stopafter, wl);
    }
}

static int stop_after_typed(void)
{
    wchar_t w[64];
    char u[128];
    GetWindowTextW(G.stopafter, w, 64);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof(u), NULL, NULL);
    return app_parse_stop_after(u);
}

/* ---- a small modal box asking for a number (the custom bitrate) ---- */

static struct {
    HWND wnd, edit;
    int done, ok;
    wchar_t text[32];
} ask;

static LRESULT CALLBACK ask_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_COMMAND && (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL)) {
        ask.ok = LOWORD(wp) == IDOK;
        if (ask.ok) GetWindowTextW(ask.edit, ask.text, 32);
        ask.done = 1;
        return 0;
    }
    if (msg == WM_CLOSE) {
        ask.done = 1;
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* Asks for a line of text (in `text`, 32 characters, which holds the suggestion); 0 if cancelled. */
static int ask_text(HWND parent, const wchar_t *title, const wchar_t *prompt, wchar_t *text)
{
    static int registered;
    HINSTANCE inst = GetModuleHandleW(NULL);
    if (!registered) {
        WNDCLASSEXW wc = {sizeof(wc)};
        wc.lpfnWndProc = ask_proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"NumberPrompt";
        RegisterClassExW(&wc);
        registered = 1;
    }
    RECT pr;
    GetWindowRect(parent, &pr);
    int w = S(320), h = S(150);
    ask.wnd = CreateWindowExW(WS_EX_DLGMODALFRAME, L"NumberPrompt", title, WS_POPUP | WS_CAPTION | WS_SYSMENU,
                              pr.left + ((pr.right - pr.left) - w) / 2, pr.top + ((pr.bottom - pr.top) - h) / 2, w, h,
                              parent, NULL, inst, NULL);
    HWND kid[4];
    kid[0] = CreateWindowExW(0, L"STATIC", prompt, WS_CHILD | WS_VISIBLE, S(12), S(10), S(280), S(20), ask.wnd, NULL,
                             inst, NULL);
    ask.edit = kid[1] =
        CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, S(12),
                        S(34), S(280), S(24), ask.wnd, NULL, inst, NULL);
    kid[2] = CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, S(130), S(70),
                             S(78), S(26), ask.wnd, (HMENU)(INT_PTR)IDOK, inst, NULL);
    kid[3] = CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP, S(214), S(70), S(78), S(26),
                             ask.wnd, (HMENU)(INT_PTR)IDCANCEL, inst, NULL);
    for (int i = 0; i < 4; i++)
        SendMessageW(kid[i], WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
    ask.done = ask.ok = 0;
    EnableWindow(parent, FALSE);
    ShowWindow(ask.wnd, SW_SHOW);
    SetFocus(ask.edit);
    SendMessageW(ask.edit, EM_SETSEL, 0, -1);
    MSG m;
    while (!ask.done && GetMessageW(&m, NULL, 0, 0) > 0)
        if (!IsDialogMessageW(ask.wnd, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    EnableWindow(parent, TRUE);
    DestroyWindow(ask.wnd);
    SetForegroundWindow(parent);
    if (!ask.ok) return 0;
    wcsncpy(text, ask.text, 31);
    text[31] = 0;
    return 1;
}

/* Asks for a number between lo and hi (in `*v`, which holds the suggestion); 0 if cancelled. */
static int ask_number(HWND parent, const wchar_t *title, const wchar_t *prompt, double *v, double lo, double hi)
{
    wchar_t cur[32];
    swprintf(cur, 32, L"%g", *v);
    if (!ask_text(parent, title, prompt, cur)) return 0;
    double x = wcstod(cur, NULL);
    *v = x < lo ? lo : x > hi ? hi : x;
    return 1;
}

static void choose_upscale(HWND h, int choice)
{
    char spec[32] = "";
    if (choice != UPSCALE_CUSTOM) {
        app_set_setting_str("upscale", upscale_choice_specs[choice]);
    } else {
        upscale_t u;
        app_setting_str("upscale", spec, sizeof(spec), "");
        wchar_t cur[32];
        utf8_to_w(upscale_choice(spec) == UPSCALE_CUSTOM ? spec : "1280x960", cur, 32);
        if (!ask_text(h, L"Custom recording size", L"WIDTHxHEIGHT (160x120 to 7680x4320):", cur)) return;
        w_to_utf8(cur, spec, sizeof(spec));
        if (upscale_parse(spec, 4, 3, &u) != 1) {
            MessageBoxW(h, L"That is not a size. Type it as WIDTHxHEIGHT, for example 1280x960.",
                        L"Custom recording size", MB_ICONWARNING);
            return;
        }
        app_set_setting_str("upscale", spec);
    }
    sync_upscale_menu();
}

/* the last quality item shows the typed bitrate */
static void custom_label(void)
{
    wchar_t t[64];
    int keep = (int)SendMessageW(G.quality, CB_GETCURSEL, 0, 0);
    swprintf(t, 64, L"H.264 custom (%g Mbit/s)...", app_setting_int("custom_kbps", 5000) / 1000.0);
    SendMessageW(G.quality, CB_DELETESTRING, 15, 0);
    SendMessageW(G.quality, CB_INSERTSTRING, 15, (LPARAM)t);
    SendMessageW(G.quality, CB_SETCURSEL, keep, 0);
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        layout();
        return 0;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)(void *)lp;
        mm->ptMinTrackSize.x = S(980);
        mm->ptMinTrackSize.y = S(420);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        if ((HWND)lp == G.status || (HWND)lp == G.labels[0] || (HWND)lp == G.labels[1] || (HWND)lp == G.labels[2] ||
            (HWND)lp == G.labels[3] || (HWND)lp == G.labels[4] || (HWND)lp == G.labels[5])
            SetTextColor((HDC)wp, GetSysColor(COLOR_GRAYTEXT));
        SetBkColor((HDC)wp, GetSysColor(COLOR_BTNFACE));
        return (LRESULT)G.bar_brush;
    case WM_DRAWITEM:
        draw_meter((DRAWITEMSTRUCT *)(void *)lp);
        return TRUE;
    case WM_TIMER:
        if (wp == TIMER_FRAME) {
            if (app_get_frame(G.app, G.frame, &G.seq)) InvalidateRect(G.preview, NULL, FALSE);
        } else {
            tick_ui();
        }
        return 0;
    case WM_HSCROLL:
        if ((HWND)lp == G.volume) app_set_volume(G.app, (int)SendMessageW(G.volume, TBM_GETPOS, 0, 0));
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) >= IDM_UPSCALE && LOWORD(wp) < IDM_UPSCALE + UPSCALE_CHOICES) {
            choose_upscale(h, LOWORD(wp) - IDM_UPSCALE);
            return 0;
        }
        switch (LOWORD(wp)) {
        case ID_INPUT:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                int i = (int)SendMessageW(G.input, CB_GETCURSEL, 0, 0);
                app_set_input(G.app, i == 1 ? DVC100_INPUT_SVIDEO : DVC100_INPUT_COMPOSITE);
                app_set_setting_int("input", i);
                update_title();
            }
            return 0;
        case ID_QUALITY:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                int q = (int)SendMessageW(G.quality, CB_GETCURSEL, 0, 0);
                if (q == 15) {
                    double mbps = app_setting_int("custom_kbps", 5000) / 1000.0;
                    if (!ask_number(h, L"Custom video bitrate", L"Average H.264 bitrate in Mbit/s (0.1 to 100):", &mbps,
                                    0.1, 100)) {
                        SendMessageW(G.quality, CB_SETCURSEL, app_setting_int("quality", 1), 0); /* the saved choice */
                        return 0;
                    }
                    app_set_setting_int("custom_kbps", (int)(mbps * 1000 + 0.5));
                    custom_label();
                }
                app_set_setting_int("quality", q);
            }
            return 0;
        case ID_DEINT: {
            int on = SendMessageW(G.deint, BM_GETCHECK, 0, 0) == BST_CHECKED;
            app_set_deinterlace(G.app, on);
            app_set_setting_int("deinterlace", on);
            return 0;
        }
        case ID_WIDE: {
            int on = SendMessageW(G.wide, BM_GETCHECK, 0, 0) == BST_CHECKED;
            app_widescreen_on = on;
            app_set_widescreen(G.app, on);
            app_set_setting_int("widescreen", on);
            InvalidateRect(G.preview, NULL, TRUE);
            return 0;
        }
        case ID_STOPAFTER:
            if (HIWORD(wp) == CBN_SELCHANGE) { /* a preset */
                int i = (int)SendMessageW(G.stopafter, CB_GETCURSEL, 0, 0);
                if (i >= 0 && i < APP_STOP_AFTERS) stop_after_set(app_stop_after_minutes[i], 0);
            } else if (HIWORD(wp) == CBN_EDITCHANGE) { /* typing a time: counts as soon as it reads as one */
                int mins = stop_after_typed();
                if (mins >= 0) stop_after_set(mins, 0);
            } else if (HIWORD(wp) == CBN_KILLFOCUS) { /* done typing: tidy the text */
                int mins = stop_after_typed();
                if (mins >= 0)
                    stop_after_set(mins, 1);
                else
                    stop_after_set(app_setting_int("stop_after_min", 0), 1);
            }
            return 0;
        case IDM_LINE21: {
            int on = !app_setting_int("line21", 0);
            app_set_show_line21(G.app, on);
            app_set_setting_int("line21", on);
            sync_advanced_menu();
            return 0;
        }
        case IDM_CAPTIONS: {
            int on = !app_setting_int("captions", 0);
            app_set_captions(G.app, on);
            app_set_setting_int("captions", on);
            sync_advanced_menu();
            if (on) show_cclog();
            return 0;
        }
        case IDM_CCLOG:
            show_cclog();
            return 0;
        case IDM_CCCLEAR:
            if (G.cclog_edit) SetWindowTextW(G.cclog_edit, L"");
            return 0;
        case ID_PREVIEW: {
            int on = SendMessageW(G.previewchk, BM_GETCHECK, 0, 0) == BST_CHECKED;
            preview_on = on;
            app_set_preview(G.app, on);
            app_set_setting_int("preview", on);
            InvalidateRect(G.preview, NULL, TRUE);
            return 0;
        }
        case ID_MONITOR: {
            int on = SendMessageW(G.monitor, BM_GETCHECK, 0, 0) == BST_CHECKED;
            app_set_monitor(G.app, on);
            app_set_setting_int("monitor", on);
            return 0;
        }
        case ID_LINEIN: {
            int on = SendMessageW(G.linein, BM_GETCHECK, 0, 0) == BST_CHECKED;
            app_set_audio_source(G.app, on); /* also saves the setting */
            set_status(app_audio_problem(G.app));
            return 0;
        }
        case ID_FOLDER:
        case IDM_CHOOSE_FOLDER:
            choose_folder();
            return 0;
        case ID_RECORD:
        case IDM_RECORD:
            toggle_record();
            return 0;
        case IDM_SNAPSHOT:
            snapshot();
            return 0;
        case IDM_OPEN_FOLDER:
            open_folder();
            return 0;
        case IDM_RCLICK_SNAP: {
            int on = !app_setting_int("right_click_snapshot", 1);
            app_set_setting_int("right_click_snapshot", on);
            CheckMenuItem(G.menu, IDM_RCLICK_SNAP, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));
            return 0;
        }
        case IDM_FULLSCREEN:
            toggle_fullscreen();
            return 0;
        case IDM_ESCAPE:
            if (G.fullscreen) toggle_fullscreen();
            return 0;
        case IDM_PICTURE:
            show_picture();
            break;
        case IDM_EXIT:
            PostMessageW(h, WM_CLOSE, 0, 0);
            return 0;
        }
        break;
    case WM_APP_RECDONE: {
        char *path = (char *)lp, msg2[1300];
        G.finishing = 0;
        EnableWindow(G.record, TRUE);
        set_recording_ui(0);
        if (wp && path) {
            snprintf(msg2, sizeof(msg2), "Saved %s", base_name(path));
            set_status(msg2);
            reveal_file(path);
        } else {
            set_status("Recording failed (ffmpeg error)");
        }
        free(path);
        InvalidateRect(G.preview, NULL, FALSE);
        return 0;
    }
    case WM_CLOSE:
        if (app_is_recording(G.app) && MessageBoxW(h, L"Stop the recording and quit?", L"A recording is in progress",
                                                   MB_ICONQUESTION | MB_OKCANCEL) != IDOK)
            return 0;
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* Runs dazzle-driver.exe (next to this program) elevated and waits for it. */
static void run_driver_installer(void)
{
    wchar_t exe[MAX_PATH + 32];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    wchar_t *slash = wcsrchr(exe, L'\\');
    if (slash) slash[1] = 0;
    wcscat(exe, L"dazzle-driver.exe");
    SHELLEXECUTEINFOW se = {sizeof(se)};
    se.fMask = SEE_MASK_NOCLOSEPROCESS;
    se.lpVerb = L"runas";
    se.lpFile = exe;
    se.lpParameters = L"install";
    se.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&se) || !se.hProcess) {
        if (GetLastError() != ERROR_CANCELLED)
            MessageBoxW(NULL, L"Could not start dazzle-driver.exe. It should be in the same folder as DazzleRecorder.",
                        L"Dazzle driver", MB_ICONERROR);
        return;
    }
    WaitForSingleObject(se.hProcess, INFINITE);
    CloseHandle(se.hProcess);
}

#include "crashreport.h"

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdline, int show)
{
    crash_report_init();
    (void)prev, (void)cmdline;
    G.inst = inst;
    { /* Vista and later; Windows XP has no such call */
        typedef BOOL(WINAPI * dpi_t)(void);
        dpi_t aware = (dpi_t)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDPIAware");
        if (aware) aware();
    }
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    HDC sdc = GetDC(NULL);
    G.dpi = GetDeviceCaps(sdc, LOGPIXELSY);
    ReleaseDC(NULL, sdc);

    dvc100_input_t input = app_setting_int("input", 0) == 1 ? DVC100_INPUT_SVIDEO : DVC100_INPUT_COMPOSITE;
    dvc100_norm_t norm = DVC100_NORM_AUTO;
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; i++) {
        if (!wcscmp(argv[i], L"--svideo")) input = DVC100_INPUT_SVIDEO;
        if (!wcscmp(argv[i], L"--composite")) input = DVC100_INPUT_COMPOSITE;
        if (!wcscmp(argv[i], L"--pal")) norm = DVC100_NORM_PAL;
        if (!wcscmp(argv[i], L"--ntsc")) norm = DVC100_NORM_NTSC;
        if (!wcscmp(argv[i], L"-v")) dvc100_set_verbose(1);
    }
    LocalFree(argv);

    char err[600];
    /* the device may be plugged in, or its driver installed, while this is up */
    while (!(G.app = app_open(input, norm, err, sizeof(err)))) {
        wchar_t w[800];
        utf8_to_w(err, w, 600);
        if (app_last_error() == DVC100_ERR_NO_DRIVER) {
            wcscat(w, L"\n\nInstall the driver now?");
            int a = MessageBoxW(NULL, w, L"Dazzle driver needed", MB_ICONWARNING | MB_YESNOCANCEL);
            if (a == IDCANCEL) return 1;
            if (a == IDYES) run_driver_installer();
            continue;
        }
        if (MessageBoxW(NULL, w, L"No Dazzle capture device available", MB_ICONERROR | MB_RETRYCANCEL) != IDRETRY)
            return 1;
    }
    G.w = app_width(G.app);
    G.h = app_height(G.app);
    G.frame = calloc((size_t)G.w * G.h, 4);

    char def[1024];
    app_default_folder(def, sizeof(def));
    app_setting_str("folder", G.folder, sizeof(G.folder), def);

    NONCLIENTMETRICSW ncm = {sizeof(ncm)};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    G.font = CreateFontIndirectW(&ncm.lfMessageFont);
    LOGFONTW lf = ncm.lfMessageFont;
    lf.lfHeight = -S(17);
    lf.lfWeight = FW_MEDIUM;
    wcscpy(lf.lfFaceName, L"Consolas");
    G.time_font = CreateFontIndirectW(&lf);
    lf = ncm.lfMessageFont;
    lf.lfHeight = -S(14);
    lf.lfWeight = FW_SEMIBOLD;
    G.badge_font = CreateFontIndirectW(&lf);
    G.bar_brush = GetSysColorBrush(COLOR_BTNFACE);

    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = preview_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.style = CS_DBLCLKS;
    wc.lpszClassName = L"DazzlePreview";
    RegisterClassExW(&wc);

    wc.lpfnWndProc = wnd_proc;
    wc.style = 0;
    wc.hbrBackground = G.bar_brush;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = L"DazzleCapture";
    RegisterClassExW(&wc);

    wc.lpfnWndProc = pic_proc;
    wc.lpszClassName = L"DazzlePicture";
    RegisterClassExW(&wc);
    InitCommonControlsEx(&(INITCOMMONCONTROLSEX){sizeof(INITCOMMONCONTROLSEX), ICC_BAR_CLASSES});

    RECT r = {0, 0, S(960), S(600 + BAR_H)};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, TRUE);
    {
        /* short screens: stay inside the work area, clear of the taskbar */
        RECT wa;
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
            if (r.bottom - r.top > wa.bottom - wa.top) r.bottom = r.top + (wa.bottom - wa.top);
            if (r.right - r.left > wa.right - wa.left) r.right = r.left + (wa.right - wa.left);
        }
    }
    G.wnd = CreateWindowExW(0, L"DazzleCapture", L"DazzleRecorder", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                            CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    build_menu();
    build_controls();
    custom_label();
    for (int i = 0; i < 5; i++) {
        char k[16];
        snprintf(k, sizeof(k), "picture%d", i);
        int v = app_setting_int(k, -1);
        if (v >= 0) app_set_picture(G.app, i, v);
    }

    SendMessageW(G.input, CB_SETCURSEL, input == DVC100_INPUT_SVIDEO ? 1 : 0, 0);
    int deint = app_setting_int("deinterlace", 1), monitor = app_setting_int("monitor", 1);
    SendMessageW(G.deint, BM_SETCHECK, deint ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(G.monitor, BM_SETCHECK, monitor ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(G.quality, CB_SETCURSEL, app_setting_int("quality", 1), 0);
    int wide = app_setting_int("widescreen", 0);
    SendMessageW(G.wide, BM_SETCHECK, wide ? BST_CHECKED : BST_UNCHECKED, 0);
    app_widescreen_on = wide;
    {
        int mins = app_setting_int("stop_after_min", -1);
        if (mins < 0) /* an older version saved the position of a preset */
            mins = app_stop_after_from_index(app_setting_int("stop_after", 0));
        stop_after_set(mins, 1);
    }
    app_set_widescreen(G.app, wide);
    preview_on = app_setting_int("preview", 1);
    SendMessageW(G.previewchk, BM_SETCHECK, preview_on ? BST_CHECKED : BST_UNCHECKED, 0);
    app_set_preview(G.app, preview_on);
    app_set_deinterlace(G.app, deint);
    app_set_monitor(G.app, monitor);
    SendMessageW(G.volume, TBM_SETPOS, TRUE, app_volume(G.app));
    int line_in = app_setting_int("line_in", 0);
    SendMessageW(G.linein, BM_SETCHECK, line_in ? BST_CHECKED : BST_UNCHECKED, 0);
    if (line_in) app_set_audio_source(G.app, 1);
    {
        int l21 = app_setting_int("line21", 0), cc = app_setting_int("captions", 0);
        app_set_show_line21(G.app, l21);
        app_set_captions(G.app, cc);
        sync_advanced_menu();
    }
    update_folder_button();
    update_title();
    set_status(app_audio_problem(G.app));
    layout();

    ACCEL acc[] = {{FCONTROL | FVIRTKEY, 'R', IDM_RECORD},
                   {FCONTROL | FVIRTKEY, 'S', IDM_SNAPSHOT},
                   {FVIRTKEY, VK_F11, IDM_FULLSCREEN},
                   {FVIRTKEY, VK_ESCAPE, IDM_ESCAPE}};
    HACCEL accel = CreateAcceleratorTableW(acc, 4);

    ShowWindow(G.wnd, show);
    upd_win_start(G.wnd, "DazzleRecorder");
    SetTimer(G.wnd, TIMER_FRAME, 15, NULL);
    SetTimer(G.wnd, TIMER_UI, 50, NULL);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (!TranslateAcceleratorW(G.wnd, accel, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    app_close(G.app); /* finishes a recording still in progress */
    CoUninitialize();
    return 0;
}
