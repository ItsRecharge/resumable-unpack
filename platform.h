// File access for Linux/macOS and Windows. All paths are UTF-8.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

struct File {
  File() {}
  ~File() { close(); }
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  bool openRead(const std::string& path);
  bool openWrite(const std::string& path);   // read and write, creates, keeps contents
  bool openLock(const std::string& path);    // fails if another process holds it
  void close();
  bool isOpen() const;
  long long readAt(void* buf, size_t n, uint64_t off);         // 0 at end of file, -1 on error
  long long writeAt(const void* buf, size_t n, uint64_t off);  // -1 on error
  bool sync();
  bool size(uint64_t& n);
  bool setSize(uint64_t n);
  bool reserve(uint64_t n);                  // really allocates the space
 private:
#ifdef _WIN32
  void* h = nullptr;
#else
  int fd = -1;
#endif
};

std::string lastError();                     // text for the most recent failure
bool pathExists(const std::string& path);
bool isLink(const std::string& path);        // symlink, or junction on Windows
bool makeDir(const std::string& path);       // true if it exists afterwards
bool makeDirs(const std::string& path);
void removeFile(const std::string& path);
void sleepMs(unsigned ms);
bool safeName(const std::string& part);      // one path component from an archive
std::string foldName(const std::string& path);  // equal for names the system treats as one file

#ifdef _WIN32
std::wstring widen(const std::string& s);
std::string narrow(const std::wstring& s);
#endif
