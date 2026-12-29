// Windows version with a window.
#include "engine.h"
#include "platform.h"
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <stdexcept>
using std::string; using std::wstring;

enum { ID_LIST = 101, ID_ADD, ID_REMOVE, ID_OUT, ID_BROWSE, ID_START, ID_PAUSE, ID_STOP, ID_BAR, ID_STATUS, ID_LABEL1, ID_LABEL2 };
enum { WM_NOTE = WM_APP, WM_PAUSED, WM_ASK, WM_FINISHED };
static const wchar_t* kTitle = L"Resumable Unpack";
static HWND g_wnd; static HFONT g_font; static HANDLE g_thread; static bool g_closing; static int g_dpi = 96;
static std::vector<wstring> g_files;

enum Kind { RETRY, OVERWRITE, SKIP };
struct Question { wstring text; Kind kind; bool yes; };
struct Result { int code; wstring text; };
struct Gui : Host {
  std::atomic<uint64_t> done{0}, total{0}; bool replaceAll = false, leftOut = false;
  std::vector<string> archives; string dir;
  void message(const string& t) override { SendMessageW(g_wnd, WM_NOTE, 0, (LPARAM)widen(t).c_str()); }
  void progress(uint64_t d, uint64_t t) override { done = d; total = t; }
  void paused(bool on) override { SendMessageW(g_wnd, WM_PAUSED, on, 0); }
  bool put(const wstring& text, Kind k) { Question q{text, k, false}; SendMessageW(g_wnd, WM_ASK, 0, (LPARAM)&q); return q.yes; }
  bool problem(const string& why) override { return put(widen(why), RETRY); }
  bool skip(const string& why) override { bool yes = put(widen(why), SKIP); leftOut |= yes; return yes; }
  bool overwrite(const string& p) override { return replaceAll || (replaceAll = put(widen(p), OVERWRITE)); }
};
static Gui g_host;

static DWORD WINAPI work(void*) {
  Result r{0, L"Finished. Every checksum is OK."};
  try { unpackAll(g_host.archives, g_host.dir, g_host); if (g_host.leftOut) r.text = L"Finished, but unsupported files were left out. The rest passed their checksums."; }
  catch (Stopped&) { r = {3, L"Stopped. Progress is saved: press Start to continue."}; }
  catch (std::bad_alloc&) { r = {1, L"Not enough memory."}; }
  catch (std::exception& e) { r = {1, widen(e.what())}; }
  SendMessageW(g_wnd, WM_FINISHED, 0, (LPARAM)&r);
  return 0;
}

static HWND item(int id) { return GetDlgItem(g_wnd, id); }
static void status(const wstring& s) { SetWindowTextW(item(ID_STATUS), s.c_str()); }
static wstring outText() { int n = GetWindowTextLengthW(item(ID_OUT)); wstring s(n + 1, 0); GetWindowTextW(item(ID_OUT), &s[0], n + 1); s.resize(n); return s; }
static void refresh() {
  bool busy = g_thread;
  for (int id : {ID_ADD, ID_BROWSE, ID_OUT, ID_LIST}) EnableWindow(item(id), !busy);
  EnableWindow(item(ID_REMOVE), !busy && SendMessageW(item(ID_LIST), LB_GETSELCOUNT, 0, 0) > 0);
  EnableWindow(item(ID_START), !busy && !g_files.empty() && !outText().empty());
  EnableWindow(item(ID_PAUSE), busy && !g_host.stop); EnableWindow(item(ID_STOP), busy && !g_host.stop);
  SetWindowTextW(item(ID_PAUSE), g_host.pause ? L"Resume" : L"Pause");
}
static void fitList() {   // scroll sideways only as far as the longest name
  HWND l = item(ID_LIST); HDC dc = GetDC(l); HGDIOBJ old = SelectObject(dc, g_font); LONG w = 0;
  for (auto& f : g_files) { SIZE s; if (GetTextExtentPoint32W(dc, f.c_str(), (int)f.size(), &s)) w = std::max(w, s.cx); }
  SelectObject(dc, old); ReleaseDC(l, dc); SendMessageW(l, LB_SETHORIZONTALEXTENT, w + 8, 0);
}
static void addFile(const wstring& f) {
  if (std::find(g_files.begin(), g_files.end(), f) != g_files.end()) return;
  g_files.push_back(f); SendMessageW(item(ID_LIST), LB_ADDSTRING, 0, (LPARAM)f.c_str());
  fitList();
  if (outText().empty()) {   // suggest a folder next to the first archive
    size_t dot = f.find_last_of(L'.'), sl = f.find_last_of(L"\\/");
    SetWindowTextW(item(ID_OUT), (dot != wstring::npos && (sl == wstring::npos || dot > sl + 1) ? f.substr(0, dot) : f + L"-unpacked").c_str());
  }
}
static void pickFiles() {
  std::vector<wchar_t> b(1 << 16); OPENFILENAMEW o = {}; o.lStructSize = sizeof o; o.hwndOwner = g_wnd;
  o.lpstrFilter = L"Archives (*.arc, *.bin, *.rsm)\0*.arc;*.bin;*.rsm\0All files\0*.*\0"; o.lpstrFile = b.data(); o.nMaxFile = (DWORD)b.size();
  o.lpstrTitle = L"Choose archives"; o.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
  if (!GetOpenFileNameW(&o)) { if (CommDlgExtendedError() == FNERR_BUFFERTOOSMALL) MessageBoxW(g_wnd, L"Too many files at once. Add them in smaller groups.", kTitle, MB_ICONWARNING); return; }
  wstring dir = b.data(); const wchar_t* p = b.data() + dir.size() + 1;
  if (!*p) addFile(dir);
  else for (; *p; p += wcslen(p) + 1) addFile(dir + (dir.back() == L'\\' ? L"" : L"\\") + p);
}
static void pickFolder() {
  BROWSEINFOW bi = {}; bi.hwndOwner = g_wnd; bi.lpszTitle = L"Unpack to:"; bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
  LPITEMIDLIST id = SHBrowseForFolderW(&bi); if (!id) return;
  wchar_t p[MAX_PATH]; if (SHGetPathFromIDListW(id, p)) SetWindowTextW(item(ID_OUT), p);
  CoTaskMemFree(id);
}
static void start() {
  g_host.archives.clear(); for (auto& f : g_files) g_host.archives.push_back(narrow(f));
  g_host.dir = narrow(outText()); g_host.stop = false; g_host.pause = false; g_host.replaceAll = false; g_host.leftOut = false; g_host.done = 0; g_host.total = 0;
  g_thread = CreateThread(nullptr, 0, work, nullptr, 0, nullptr);
  if (!g_thread) MessageBoxW(g_wnd, L"Could not start unpacking.", kTitle, MB_ICONERROR);
  else SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
  refresh();
}
static int px(int v) { return MulDiv(v, g_dpi, 96); }
static void layout(int w, int h) {
  int m = px(12), bw = px(92), bh = px(28), y = m, right = w - m - bw;
  auto put = [](int id, int x, int y, int w, int h) { MoveWindow(item(id), x, y, w, h, TRUE); };
  put(ID_LABEL1, m, y, w - 2 * m, px(18)); y += px(20);
  int lh = std::max(px(60), h - px(222)); put(ID_LIST, m, y, right - 2 * m + px(4), lh); put(ID_ADD, right, y, bw, bh); put(ID_REMOVE, right, y + bh + px(6), bw, bh);
  y += lh + px(10); put(ID_LABEL2, m, y, w - 2 * m, px(18)); y += px(20);
  put(ID_OUT, m, y, right - 2 * m + px(4), px(24)); put(ID_BROWSE, right, y - px(2), bw, bh); y += px(38);
  put(ID_BAR, m, y, w - 2 * m, px(18)); y += px(26); put(ID_STATUS, m, y, w - 2 * m, px(36)); y += px(42);
  put(ID_START, m, y, bw, bh); put(ID_PAUSE, m + bw + px(6), y, bw, bh); put(ID_STOP, m + 2 * (bw + px(6)), y, bw, bh);
}
static wstring mb(uint64_t n) { wchar_t b[32]; swprintf(b, 32, L"%.1f MB", n / 1048576.0); return b; }

static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
  static wstring current;
  switch (m) {
  case WM_CREATE: {
    g_wnd = w;
    auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id, DWORD ex = 0) {
      HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, w, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
      SendMessageW(c, WM_SETFONT, (WPARAM)g_font, 0); };
    mk(L"STATIC", L"&Archives (you can also drop them here):", 0, ID_LABEL1);
    mk(L"LISTBOX", L"", WS_TABSTOP | WS_VSCROLL | WS_HSCROLL | LBS_NOINTEGRALHEIGHT | LBS_EXTENDEDSEL | LBS_NOTIFY, ID_LIST, WS_EX_CLIENTEDGE);
    mk(L"BUTTON", L"A&dd...", WS_TABSTOP, ID_ADD); mk(L"BUTTON", L"&Remove", WS_TABSTOP, ID_REMOVE);
    mk(L"STATIC", L"&Unpack to:", 0, ID_LABEL2);
    mk(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, ID_OUT, WS_EX_CLIENTEDGE); mk(L"BUTTON", L"&Browse...", WS_TABSTOP, ID_BROWSE);
    mk(PROGRESS_CLASSW, L"", 0, ID_BAR); mk(L"STATIC", L"Add one or more archives to begin.", SS_NOPREFIX, ID_STATUS);
    mk(L"BUTTON", L"&Start", WS_TABSTOP | BS_DEFPUSHBUTTON, ID_START); mk(L"BUTTON", L"&Pause", WS_TABSTOP, ID_PAUSE); mk(L"BUTTON", L"S&top", WS_TABSTOP, ID_STOP);
    SendMessageW(item(ID_BAR), PBM_SETRANGE32, 0, 1000);
    DragAcceptFiles(w, TRUE); SetTimer(w, 1, 200, nullptr); refresh(); return 0; }
  case WM_SIZE: layout(LOWORD(lp), HIWORD(lp)); return 0;
  case WM_GETMINMAXINFO: ((MINMAXINFO*)lp)->ptMinTrackSize = {px(480), px(360)}; return 0;
  case WM_DROPFILES: {
    HDROP d = (HDROP)wp;
    if (!g_thread) for (UINT i = 0, n = DragQueryFileW(d, ~0u, nullptr, 0); i < n; i++) { wstring f(DragQueryFileW(d, i, nullptr, 0) + 1, 0); DragQueryFileW(d, i, &f[0], (UINT)f.size()); f.pop_back(); addFile(f); }
    DragFinish(d); refresh(); return 0; }
  case WM_TIMER:
    if (g_thread && g_host.total) {
      uint64_t d = g_host.done, t = g_host.total; SendMessageW(item(ID_BAR), PBM_SETPOS, (WPARAM)(d * 1000.0 / t), 0);
      if (!g_host.pause && !g_host.stop) status(current + L"\n" + mb(d) + L" of " + mb(t));
    }
    return 0;
  case WM_NOTE: current = (const wchar_t*)lp; status(current); return 0;
  case WM_PAUSED: if (wp) status(L"Paused. Progress is saved, so you can also close this window."); return 0;
  case WM_ASK: {
    Question* q = (Question*)lp;
    if (g_closing) return 0;
    if (q->kind == SKIP) q->yes = MessageBoxW(w, (q->text + L"\n\nUnpack the rest?").c_str(), kTitle, MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) == IDYES;
    else if (q->kind == OVERWRITE) q->yes = MessageBoxW(w, (L"This file already exists:\n\n" + q->text + L"\n\nReplace it, and any other files with matching names?").c_str(), kTitle, MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) == IDYES;
    else q->yes = MessageBoxW(w, (L"Unpacking is paused.\n\n" + q->text + L"\n\nFix the problem and choose Retry to carry on, or Cancel to stop and continue later.").c_str(), kTitle, MB_RETRYCANCEL | MB_ICONWARNING) == IDRETRY;
    return 0; }
  case WM_FINISHED: {
    Result r = *(Result*)lp; CloseHandle(g_thread); g_thread = nullptr; SetThreadExecutionState(ES_CONTINUOUS);
    if (g_closing) { DestroyWindow(w); return 0; }
    if (r.code == 0) SendMessageW(item(ID_BAR), PBM_SETPOS, 1000, 0);
    g_host.pause = false; status(r.text); refresh();
    return 0; }
  case WM_COMMAND:
    switch (LOWORD(wp)) {
    case ID_ADD: pickFiles(); break;
    case ID_REMOVE: for (int i = (int)g_files.size() - 1; i >= 0; i--) if (SendMessageW(item(ID_LIST), LB_GETSEL, i, 0) > 0) { SendMessageW(item(ID_LIST), LB_DELETESTRING, i, 0); g_files.erase(g_files.begin() + i); } fitList(); break;
    case ID_BROWSE: pickFolder(); break;
    case ID_START: case IDOK: if (IsWindowEnabled(item(ID_START))) start(); break;
    case ID_PAUSE: g_host.pause = !g_host.pause; if (g_host.pause) status(L"Pausing..."); break;
    case ID_STOP: g_host.stop = true; status(L"Saving progress..."); break;
    }
    refresh(); return 0;
  case WM_CLOSE:
    if (g_thread) { g_closing = true; g_host.stop = true; status(L"Saving progress before closing..."); refresh(); } else DestroyWindow(w);
    return 0;
  case WM_ENDSESSION: if (wp && g_thread) g_host.stop = true; return 0;
  case WM_DESTROY: PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(w, m, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); INITCOMMONCONTROLSEX ic = {sizeof ic, ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES}; InitCommonControlsEx(&ic);
  HDC dc = GetDC(nullptr); g_dpi = GetDeviceCaps(dc, LOGPIXELSX); ReleaseDC(nullptr, dc);
  NONCLIENTMETRICSW nm = {}; nm.cbSize = sizeof nm; SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0); g_font = CreateFontIndirectW(&nm.lfMessageFont);
  WNDCLASSW wc = {}; wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"ResumableUnpack"; wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
  wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW); wc.hIcon = LoadIconW(nullptr, (LPCWSTR)IDI_APPLICATION); RegisterClassW(&wc);
  HWND w = CreateWindowExW(0, wc.lpszClassName, kTitle, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, px(600), px(420), nullptr, nullptr, inst, nullptr);
  int n; wchar_t** a = CommandLineToArgvW(GetCommandLineW(), &n);
  for (int i = 1; i < n; i++) { wstring f(32768, 0); f.resize(GetFullPathNameW(a[i], 32768, &f[0], nullptr)); addFile(f); }
  LocalFree(a); refresh(); ShowWindow(w, show);
  MSG msg; while (GetMessageW(&msg, nullptr, 0, 0) > 0) if (!IsDialogMessageW(w, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
  return 0;
}
