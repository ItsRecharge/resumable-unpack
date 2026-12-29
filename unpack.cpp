// unpack: extracts .rsm archives and can stop and continue at a saved state.
// Usage: unpack [--every MB] [--on-error ask|wait|quit] OUTDIR FILE.rsm...
// Exit codes: 0 done, 1 error, 3 stopped with progress saved.
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "lzma/LzmaDec.h"
namespace fs = std::filesystem;
using std::string; using std::vector;
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;

static volatile sig_atomic_t g_stop = 0;
static void onSignal(int) { g_stop = 1; }
struct Stopped {};
static string g_onError = "ask";
static u64 g_every = 64ull << 20;

static u32 crcTab[8][256];
static void crcInit() {
  for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; crcTab[0][i] = c; }
  for (int t = 1; t < 8; t++) for (int i = 0; i < 256; i++) crcTab[t][i] = crcTab[0][crcTab[t-1][i] & 255] ^ (crcTab[t-1][i] >> 8);
}
static u32 crc32(u32 crc, const u8* p, size_t n) {  // assumes little endian
  crc = ~crc;
  for (; n >= 8; n -= 8, p += 8) {
    u32 a, b; memcpy(&a, p, 4); memcpy(&b, p + 4, 4); a ^= crc;
    crc = crcTab[7][a & 255] ^ crcTab[6][a >> 8 & 255] ^ crcTab[5][a >> 16 & 255] ^ crcTab[4][a >> 24]
        ^ crcTab[3][b & 255] ^ crcTab[2][b >> 8 & 255] ^ crcTab[1][b >> 16 & 255] ^ crcTab[0][b >> 24];
  }
  while (n--) crc = crcTab[0][(crc ^ *p++) & 255] ^ (crc >> 8);
  return ~crc;
}
static string sysErr(const string& what) { return what + ": " + strerror(errno); }

// The decoder is still intact in memory here, so "retry" carries on exactly.
static void pauseOrStop(const string& why) {
  fprintf(stderr, "\nPaused: %s\n", why.c_str());
  if (g_onError == "wait") { for (int i = 0; i < 10 && !g_stop; i++) usleep(100000); if (g_stop) throw Stopped(); return; }
  if (g_onError == "ask") {
    fprintf(stderr, "Fix the problem, then press Enter to continue, or type q to stop: ");
    char line[64]; if (fgets(line, sizeof line, stdin) && line[0] != 'q' && !g_stop) return;
  }
  throw Stopped();
}
struct Fd { int fd = -1; ~Fd() { if (fd >= 0) close(fd); } };
static void readAt(int fd, void* buf, size_t n, u64 off, const char* what) {
  for (u8* p = (u8*)buf; n;) { ssize_t r = pread(fd, p, n, off);
    if (r < 0 && errno == EINTR) continue;
    if (r < 0) throw std::runtime_error(sysErr(what));
    if (!r) throw std::runtime_error(string(what) + ": file is too short");
    p += r; n -= r; off += r; }
}

// All extracted files, seen as one long stream.
struct Output {
  struct F { string path; u64 start, size; };
  vector<F> files; int fd = -1; size_t cur = SIZE_MAX; bool writable = false;
  ~Output() { if (fd >= 0) close(fd); }
  size_t find(u64 pos) { size_t lo = 0, hi = files.size();
    while (hi - lo > 1) { size_t m = (lo + hi) / 2; if (files[m].start <= pos) lo = m; else hi = m; } return lo; }
  void write(u64 pos, const u8* p, size_t n) {
    while (n) {
      size_t i = find(pos); u64 in = pos - files[i].start; size_t k = std::min<u64>(n, files[i].size - in);
      if (i != cur) {
        sync(); int f;
        while ((f = open(files[i].path.c_str(), O_RDWR | O_CREAT, 0644)) < 0) pauseOrStop(sysErr("cannot open " + files[i].path));
        if (fd >= 0) close(fd);
        fd = f; cur = i;
      }
      ssize_t w = pwrite(fd, p, k, in);
      if (w <= 0) { if (w < 0 && errno == EINTR) continue; pauseOrStop(sysErr("cannot write " + files[i].path)); continue; }
      p += w; n -= w; pos += w;
    }
  }
  void read(u64 pos, u8* p, size_t n) {
    while (n) { size_t i = find(pos); u64 in = pos - files[i].start; size_t k = std::min<u64>(n, files[i].size - in);
      if (i == cur) readAt(fd, p, k, in, files[i].path.c_str());
      else { Fd f; f.fd = open(files[i].path.c_str(), O_RDONLY); if (f.fd < 0) throw std::runtime_error(sysErr(files[i].path)); readAt(f.fd, p, k, in, files[i].path.c_str()); }
      p += k; n -= k; pos += k; }
  }
  void sync() { while (fd >= 0 && fsync(fd)) pauseOrStop(sysErr("cannot flush output")); }
};

// Everything the engine needs, apart from the LZMA tables and dictionary.
struct State {
  u32 headerCrc; u32 outCrc; u64 inPos, outPos, seq;
  u32 opType, opLen; u64 opSrc; u8 opHdr[13]; u8 opHave; u8 pad[2];
  u32 range, code, processedPos, checkDicSize, reps[4], state, remainLen, tempBufSize;
  u64 dicPos; u8 tempBuf[LZMA_REQUIRED_INPUT_MAX];
};

static void* szAlloc(ISzAllocPtr, size_t n) { return malloc(n); }
static void szFree(ISzAllocPtr, void* p) { free(p); }
static const ISzAlloc g_alloc = { szAlloc, szFree };

struct Unpacker {
  string archive; Fd in; Output out; State st; CLzmaDec dec; vector<u8> dic, head;
  u64 total = 0; u32 wantCrc = 0; string slot[2], doneFile;
  Unpacker() { memset(&st, 0, sizeof st); LzmaDec_CONSTRUCT(&dec) }
  ~Unpacker() { LzmaDec_FreeProbs(&dec, &g_alloc); }

  void openArchive() {
    if (in.fd >= 0) close(in.fd);
    in.fd = open(archive.c_str(), O_RDONLY);
    if (in.fd < 0) throw std::runtime_error(sysErr(archive));
    u8 h[14]; readAt(in.fd, h, 14, 0, archive.c_str());
    if (memcmp(h, "RSUM1", 6)) throw std::runtime_error(archive + ": not an .rsm archive");
    u32 n, c; memcpy(&n, h + 6, 4); memcpy(&c, h + 10, 4);
    if (n < 21 || n > (64u << 20)) throw std::runtime_error(archive + ": damaged header");
    vector<u8> b(n); readAt(in.fd, b.data(), n, 14, archive.c_str());
    if (crc32(0, b.data(), n) != c) throw std::runtime_error(archive + ": damaged header");
    if (st.headerCrc && st.headerCrc != c) throw std::runtime_error(archive + ": replaced by a different archive");
    st.headerCrc = c; head = b;
  }
  void parseHeader(const fs::path& dir) {
    u32 count; memcpy(&total, &head[0], 8); memcpy(&wantCrc, &head[8], 4); memcpy(&count, &head[12], 4);
    size_t p = 21; u64 at = 0;
    for (u32 i = 0; i < count; i++) {
      u16 nl; u64 sz; if (p + 10 > head.size()) throw std::runtime_error("damaged file table");
      memcpy(&nl, &head[p], 2); memcpy(&sz, &head[p+2], 8); p += 10;
      if (p + nl > head.size() || sz > total - at) throw std::runtime_error("damaged file table");
      string name((char*)&head[p], nl); p += nl; fs::path rel(name);
      bool bad = name.empty() || rel.is_absolute() || name.find('\\') != string::npos || name.find('\0') != string::npos || *rel.begin() == ".resume";
      for (auto& part : rel) if (part == ".." || part == ".") bad = true;
      if (bad) throw std::runtime_error("unsafe file name in archive: " + name);
      fs::path full = dir / rel, walk = dir;
      for (auto& part : rel) { walk /= part; if (fs::is_symlink(walk)) throw std::runtime_error("refusing to write through link: " + walk.string()); }
      fs::create_directories(full.parent_path());
      if (sz) out.files.push_back({full.string(), at, sz});
      else { Fd f; f.fd = open(full.c_str(), O_WRONLY | O_CREAT, 0644); if (f.fd < 0) throw std::runtime_error(sysErr(full.string())); }
      at += sz;
    }
    if (at != total) throw std::runtime_error("damaged file table");
  }
  void initDecoder() {
    if (LzmaDec_AllocateProbs(&dec, &head[16], 5, &g_alloc) != SZ_OK) throw std::runtime_error("bad settings or not enough memory");
    if (dec.prop.dicSize > (1u << 30)) throw std::runtime_error("dictionary too large");
    dic.resize(std::max<u32>(dec.prop.dicSize, 1 << 16)); dec.dic = dic.data(); dec.dicBufSize = dic.size(); LzmaDec_Init(&dec);
  }

  // Saving: two full-size slots reserved up front, written in turn. A crash
  // mid-save spoils one slot at most, and a full disk cannot block a save.
  size_t slotSize() { return sizeof(State) + dec.numProbs * sizeof(CLzmaProb) + dic.size() + 4; }
  void save() {
    out.sync();
    st.seq++;
    st.range = dec.range; st.code = dec.code; st.processedPos = dec.processedPos; st.checkDicSize = dec.checkDicSize;
    for (int i = 0; i < 4; i++) st.reps[i] = dec.reps[i];
    st.state = dec.state; st.remainLen = dec.remainLen; st.tempBufSize = dec.tempBufSize; st.dicPos = dec.dicPos;
    memcpy(st.tempBuf, dec.tempBuf, sizeof st.tempBuf);
    vector<u8> b(slotSize()); u8* p = b.data();
    memcpy(p, &st, sizeof st); p += sizeof st;
    memcpy(p, dec.probs, dec.numProbs * sizeof(CLzmaProb)); p += dec.numProbs * sizeof(CLzmaProb);
    memcpy(p, dic.data(), dic.size()); p += dic.size();
    u32 c = crc32(0, b.data(), b.size() - 4); memcpy(p, &c, 4);
    Fd f; f.fd = open(slot[st.seq & 1].c_str(), O_WRONLY);
    if (f.fd < 0) throw std::runtime_error(sysErr("cannot save progress"));
    for (size_t off = 0; off < b.size();) { ssize_t w = pwrite(f.fd, &b[off], b.size() - off, off);
      if (w < 0) { if (errno == EINTR) continue; throw std::runtime_error(sysErr("cannot save progress")); } off += w; }
    if (fsync(f.fd)) throw std::runtime_error(sysErr("cannot save progress"));
  }
  bool load() {
    vector<u8> best; State bs; bs.seq = 0;
    for (auto& s : slot) {
      Fd f; f.fd = open(s.c_str(), O_RDONLY); struct stat sb;
      if (f.fd < 0 || fstat(f.fd, &sb) || (size_t)sb.st_size != slotSize()) continue;
      vector<u8> b(slotSize()); readAt(f.fd, b.data(), b.size(), 0, s.c_str());
      u32 c; memcpy(&c, &b[b.size() - 4], 4); State t; memcpy(&t, b.data(), sizeof t);
      if (c != crc32(0, b.data(), b.size() - 4) || t.headerCrc != st.headerCrc || t.seq <= bs.seq) continue;
      bs = t; best.swap(b);
    }
    if (!bs.seq) return false;
    st = bs; const u8* p = best.data() + sizeof st;
    memcpy(dec.probs, p, dec.numProbs * sizeof(CLzmaProb)); p += dec.numProbs * sizeof(CLzmaProb);
    memcpy(dic.data(), p, dic.size());
    dec.range = st.range; dec.code = st.code; dec.processedPos = st.processedPos; dec.checkDicSize = st.checkDicSize;
    for (int i = 0; i < 4; i++) dec.reps[i] = st.reps[i];
    dec.state = st.state; dec.remainLen = st.remainLen; dec.tempBufSize = st.tempBufSize; dec.dicPos = st.dicPos;
    memcpy(dec.tempBuf, st.tempBuf, sizeof st.tempBuf);
    return true;
  }
  void reserveSlots() {
    for (auto& s : slot) { Fd f; f.fd = open(s.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
      int e = f.fd < 0 ? errno : posix_fallocate(f.fd, 0, slotSize());
      if (e) throw std::runtime_error(string("cannot reserve space for progress: ") + strerror(e)); }
  }

  void emit(const u8* p, size_t n) {
    if (n > total - st.outPos) throw std::runtime_error("archive holds more data than it should");
    out.write(st.outPos, p, n); st.outCrc = crc32(st.outCrc, p, n); st.outPos += n;
  }
  // Stage 2: rebuild long-range duplicates. May stop anywhere within an op.
  void stage2(const u8* p, size_t n) {
    while (n) {
      if (st.opHave < 13) {
        size_t k = std::min<size_t>(13 - st.opHave, n); memcpy(st.opHdr + st.opHave, p, k); st.opHave += k; p += k; n -= k;
        if (st.opHave < 13) return;
        st.opType = st.opHdr[0]; memcpy(&st.opLen, st.opHdr + 1, 4); memcpy(&st.opSrc, st.opHdr + 5, 8);
        if (st.opType > 1) throw std::runtime_error("bad data in stage 2");
        if (st.opType == 1) {
          if (st.opSrc > st.outPos || st.opLen > st.outPos - st.opSrc) throw std::runtime_error("bad repeat in stage 2");
          vector<u8> b(1 << 20);
          while (st.opLen) { size_t k2 = std::min<size_t>(st.opLen, b.size()); out.read(st.opSrc, b.data(), k2); emit(b.data(), k2); st.opSrc += k2; st.opLen -= k2; }
          st.opHave = 0;
        }
      } else {
        size_t k = std::min<size_t>(st.opLen, n); emit(p, k); p += k; n -= k; st.opLen -= k;
      }
      if (st.opHave == 13 && !st.opLen) st.opHave = 0;
    }
  }
  // Damage is caught here, before the decoder sees it, so state stays good.
  bool readChunk(vector<u8>& b) {
    for (;;) {
      string why;
      try {
        u32 h[2]; readAt(in.fd, h, 8, st.inPos, archive.c_str());
        if (!h[0]) return false;
        if (h[0] > (16u << 20)) why = "damaged length";
        else { b.resize(h[0]); readAt(in.fd, b.data(), h[0], st.inPos + 8, archive.c_str());
          if (crc32(0, b.data(), h[0]) == h[1]) return true;
          why = "damaged data"; }
        why = archive + ": " + why + " at byte " + std::to_string(st.inPos);
      } catch (std::runtime_error& e) { why = e.what(); }
      pauseOrStop(why + " (replace this file with a good copy)");
      try { openArchive(); } catch (std::runtime_error& e) { fprintf(stderr, "%s\n", e.what()); }
    }
  }
  void run(const string& path, const fs::path& dir) {
    archive = path; openArchive();
    fs::path rd = dir / ".resume"; fs::create_directories(rd);
    char id[16]; snprintf(id, sizeof id, "%08x", st.headerCrc);
    string base = (rd / (fs::path(path).filename().string() + "." + id)).string();
    slot[0] = base + ".a"; slot[1] = base + ".b"; doneFile = base + ".done";
    if (fs::exists(doneFile)) { printf("%s: already done, skipped\n", path.c_str()); return; }
    parseHeader(dir); initDecoder();
    if (load()) printf("%s: resuming at %llu of %llu bytes\n", path.c_str(), (unsigned long long)st.outPos, (unsigned long long)total);
    else { st.inPos = 14 + head.size(); reserveSlots(); save(); printf("%s: starting, %llu bytes\n", path.c_str(), (unsigned long long)total); }
    fflush(stdout);
    vector<u8> b; u64 last = st.outPos; bool ended = false;
    while (readChunk(b)) {
      size_t off = 0;
      for (;;) {
        if (dec.dicPos == dec.dicBufSize) dec.dicPos = 0;
        SizeT from = dec.dicPos, len = b.size() - off; ELzmaStatus status;
        SizeT lim = std::min<SizeT>(dec.dicBufSize, from + (1 << 20));
        SRes r = LzmaDec_DecodeToDic(&dec, lim, &b[off], &len, LZMA_FINISH_ANY, &status);
        off += len; stage2(&dic[from], dec.dicPos - from);
        if (r != SZ_OK) throw std::runtime_error("LZMA data error");
        if (status == LZMA_STATUS_FINISHED_WITH_MARK) { ended = true; break; }
        if (off == b.size() && dec.dicPos < lim) break;
        if (off == b.size() && !len && dec.dicPos == from) break;
      }
      st.inPos += 8 + b.size();
      if (g_stop) { save(); throw Stopped(); }
      if (st.outPos - last >= g_every) { save(); last = st.outPos; printf("  saved at %llu\n", (unsigned long long)st.outPos); fflush(stdout); }
      if (ended) break;
    }
    if (st.outPos != total || st.outCrc != wantCrc) throw std::runtime_error("final check failed: output does not match");
    out.sync();
    Fd f; f.fd = open(doneFile.c_str(), O_WRONLY | O_CREAT, 0644); if (f.fd < 0) throw std::runtime_error(sysErr(doneFile)); fsync(f.fd);
    fs::remove(slot[0]); fs::remove(slot[1]);
    printf("%s: done, checksum OK\n", path.c_str());
  }
};

int main(int argc, char** argv) {
  vector<string> a;
  for (int i = 1; i < argc; i++) { string s = argv[i];
    if (s == "--every" && i + 1 < argc) g_every = std::max(1ull, strtoull(argv[++i], 0, 10)) << 20;
    else if (s == "--on-error" && i + 1 < argc) g_onError = argv[++i];
    else a.push_back(s); }
  if (a.size() < 2 || (g_onError != "ask" && g_onError != "wait" && g_onError != "quit")) {
    fprintf(stderr, "Usage: unpack [--every MB] [--on-error ask|wait|quit] OUTDIR FILE.rsm...\n"); return 1; }
  crcInit();
  struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = onSignal; sigaction(SIGINT, &sa, 0); sigaction(SIGTERM, &sa, 0);
  try { fs::create_directories(a[0]); for (size_t i = 1; i < a.size(); i++) { Unpacker u; u.run(a[i], a[0]); } }
  catch (Stopped&) { fprintf(stderr, "\nStopped. Progress is saved; run the same command to continue.\n"); return 3; }
  catch (std::exception& e) { fprintf(stderr, "\nError: %s\n", e.what()); return 1; }
}
