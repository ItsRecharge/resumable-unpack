#include "platform.h"
#include <windows.h>
#include <winioctl.h>
#include <cstring>
using std::string; using std::wstring;

wstring widen(const string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  wstring w(n, 0); MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n); return w;
}
string narrow(const wstring& w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  string s(n, 0); WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr); return s;
}
// Full path with the \\?\ prefix, so paths over 260 characters work.
static wstring native(const string& p) {
  wstring w = widen(p);
  if (w.compare(0, 4, L"\\\\?\\") == 0) { for (auto& c : w) if (c == L'/') c = L'\\'; return w; }
  DWORD n = GetFullPathNameW(w.c_str(), 0, nullptr, nullptr);
  if (!n) return w;
  wstring f(n, 0); f.resize(GetFullPathNameW(w.c_str(), n, &f[0], nullptr));
  return f.compare(0, 2, L"\\\\") == 0 ? L"\\\\?\\UNC\\" + f.substr(2) : L"\\\\?\\" + f;
}
static void* openFile(const string& p, DWORD access, DWORD share, DWORD how) {
  HANDLE h = CreateFileW(native(p).c_str(), access, share, nullptr, how, FILE_ATTRIBUTE_NORMAL, nullptr);
  return h == INVALID_HANDLE_VALUE ? nullptr : h;
}
bool File::openRead(const string& p) { close(); h = openFile(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING); return h; }
bool File::openWrite(const string& p) { close(); h = openFile(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_ALWAYS); return h; }
bool File::openLock(const string& p) { close(); h = openFile(p, GENERIC_READ | GENERIC_WRITE, 0, OPEN_ALWAYS); return h; }
void File::close() { if (h) CloseHandle(h); h = nullptr; }
bool File::isOpen() const { return h; }
static OVERLAPPED at(uint64_t off) { OVERLAPPED o = {}; o.Offset = (DWORD)off; o.OffsetHigh = (DWORD)(off >> 32); return o; }
long long File::readAt(void* b, size_t n, uint64_t off) {
  OVERLAPPED o = at(off); DWORD got = 0;
  if (ReadFile(h, b, (DWORD)(n < (1u << 30) ? n : 1u << 30), &got, &o)) return got;
  return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
}
long long File::writeAt(const void* b, size_t n, uint64_t off) {
  OVERLAPPED o = at(off); DWORD put = 0;
  return WriteFile(h, b, (DWORD)(n < (1u << 30) ? n : 1u << 30), &put, &o) ? (long long)put : -1;
}
bool File::sync() { return FlushFileBuffers(h); }
bool File::size(uint64_t& n) { LARGE_INTEGER s; if (!GetFileSizeEx(h, &s)) return false; n = s.QuadPart; return true; }
bool File::setSize(uint64_t n) { LARGE_INTEGER s; s.QuadPart = n; return SetFilePointerEx(h, s, nullptr, FILE_BEGIN) && SetEndOfFile(h); }
bool File::reserve(uint64_t n) {   // written out, as some file systems allocate lazily
  static const char z[65536] = {0};
  for (uint64_t o = 0; o < n; o += sizeof z) if (writeAt(z, n - o < sizeof z ? (size_t)(n - o) : sizeof z, o) < 0) return false;
  return sync();
}
string lastError() {
  DWORD e = GetLastError(); wchar_t* t = nullptr;
  DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, (LPWSTR)&t, 0, nullptr);
  while (n && (t[n-1] == L'\n' || t[n-1] == L'\r' || t[n-1] == L'.' || t[n-1] == L' ')) n--;
  string s = n ? narrow(wstring(t, n)) : "error " + std::to_string(e);
  if (t) LocalFree(t);
  return s;
}
bool pathExists(const string& p) { return GetFileAttributesW(native(p).c_str()) != INVALID_FILE_ATTRIBUTES; }
bool isLink(const string& p) {
  WIN32_FIND_DATAW d; HANDLE f = FindFirstFileW(native(p).c_str(), &d);
  if (f == INVALID_HANDLE_VALUE) return false;
  FindClose(f);
  // Cloud-drive placeholders are reparse points too; only name surrogates redirect.
  return (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(d.dwReserved0);
}
bool makeDir(const string& p) {
  wstring w = native(p);
  if (CreateDirectoryW(w.c_str(), nullptr)) return true;
  DWORD e = GetLastError(), a = GetFileAttributesW(w.c_str());
  if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return true;
  SetLastError(e); return false;
}
bool makeDirs(const string& p) {
  if (makeDir(p)) return true;
  if (GetLastError() != ERROR_PATH_NOT_FOUND) return false;
  size_t i = p.find_last_of("/\\");
  return i != string::npos && i > 0 && makeDirs(p.substr(0, i)) && makeDir(p);
}
void removeFile(const string& p) { DeleteFileW(native(p).c_str()); }
void sleepMs(unsigned ms) { Sleep(ms); }
bool safeName(const string& s) {
  // With the \\?\ prefix Windows would create names that Explorer cannot open or
  // delete. A colon would write to a hidden stream; ~ could match a short name.
  if (s.empty() || s.back() == '.' || s.back() == ' ') return false;
  for (unsigned char c : s) if (c < 32 || strchr("<>:\"/\\|?*", c)) return false;
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0)) return false;
  string b = foldName(s.substr(0, s.find('.')));
  while (!b.empty() && b.back() == ' ') b.pop_back();
  if (b == "CON" || b == "PRN" || b == "AUX" || b == "NUL" || b == "CONIN$" || b == "CONOUT$") return false;
  if (b.compare(0, 3, "COM") == 0 || b.compare(0, 3, "LPT") == 0) {
    string d = b.substr(3);
    if ((d.size() == 1 && d[0] >= '0' && d[0] <= '9') || d == "\xC2\xB9" || d == "\xC2\xB2" || d == "\xC2\xB3") return false;
  }
  return foldName(s).compare(0, 7, "RESUME~") != 0;
}
string foldName(const string& p) { wstring w = widen(p); if (!w.empty()) CharUpperBuffW(&w[0], (DWORD)w.size()); return narrow(w); }
