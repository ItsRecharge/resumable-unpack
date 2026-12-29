#include "platform.h"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
using std::string;

bool File::openRead(const string& p) { close(); fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC); return fd >= 0; }
bool File::openWrite(const string& p) { close(); fd = ::open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644); return fd >= 0; }
bool File::openLock(const string& p) { return openWrite(p) && !flock(fd, LOCK_EX | LOCK_NB); }
void File::close() { if (fd >= 0) ::close(fd); fd = -1; }
bool File::isOpen() const { return fd >= 0; }
long long File::readAt(void* b, size_t n, uint64_t off) { ssize_t r; do r = pread(fd, b, n, off); while (r < 0 && errno == EINTR); return r; }
long long File::writeAt(const void* b, size_t n, uint64_t off) { ssize_t r; do r = pwrite(fd, b, n, off); while (r < 0 && errno == EINTR); return r; }
bool File::sync() { return !fsync(fd); }
bool File::size(uint64_t& n) { struct stat s; if (fstat(fd, &s)) return false; n = s.st_size; return true; }
bool File::setSize(uint64_t n) { return !ftruncate(fd, n); }
bool File::reserve(uint64_t n) {
#ifdef __APPLE__
  char z[65536] = {0};
  for (uint64_t o = 0; o < n; o += sizeof z) if (writeAt(z, n - o < sizeof z ? n - o : sizeof z, o) < 0) return false;
  return true;
#else
  int e = posix_fallocate(fd, 0, n); errno = e; return !e;
#endif
}
string lastError() { return strerror(errno); }
bool pathExists(const string& p) { struct stat s; return !lstat(p.c_str(), &s); }
bool isLink(const string& p) { struct stat s; return !lstat(p.c_str(), &s) && S_ISLNK(s.st_mode); }
bool makeDir(const string& p) { struct stat s; return !mkdir(p.c_str(), 0755) || (!stat(p.c_str(), &s) && S_ISDIR(s.st_mode)); }
bool makeDirs(const string& p) {
  for (size_t i = 1; i < p.size(); i++) if (p[i] == '/' && !makeDir(p.substr(0, i))) return false;
  return makeDir(p);
}
void removeFile(const string& p) { unlink(p.c_str()); }
void sleepMs(unsigned ms) { usleep(ms * 1000); }
bool safeName(const string& s) { return !s.empty() && s != "." && s != ".." && s.find('\\') == string::npos && s.find('\0') == string::npos; }
string foldName(const string& p) { return p; }
