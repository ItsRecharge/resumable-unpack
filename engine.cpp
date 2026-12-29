#include "engine.h"
#include "platform.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <stdexcept>
#include "lzma/LzmaDec.h"
using std::string; using std::vector;
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;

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
static string sysErr(const string& what) { return what + ": " + lastError(); }
static std::runtime_error err(const string& s) { return std::runtime_error(s); }

static void ask(Host& host, const string& why) { if (host.stop || !host.problem(why) || host.stop) throw Stopped(); }
static void readAll(File& f, void* buf, size_t n, u64 off, const string& what) {
  for (u8* p = (u8*)buf; n;) {
    long long r = f.readAt(p, n, off);
    if (r < 0) throw err(sysErr(what));
    if (!r) throw err(what + ": file is too short");
    p += r; n -= r; off += r;
  }
}

// All extracted files, seen as one long stream.
struct Output {
  struct F { string path; u64 start, size; };
  Host& host; vector<F> files; File cur; size_t curIdx = SIZE_MAX;
  Output(Host& h) : host(h) {}
  size_t find(u64 pos) {
    size_t lo = 0, hi = files.size();
    while (hi - lo > 1) { size_t m = (lo + hi) / 2; if (files[m].start <= pos) lo = m; else hi = m; }
    return lo;
  }
  void write(u64 pos, const u8* p, size_t n) {
    while (n) {
      size_t i = find(pos); u64 in = pos - files[i].start; size_t k = (size_t)std::min<u64>(n, files[i].size - in);
      if (i != curIdx) {
        sync(); curIdx = SIZE_MAX;
        // Setting the size drops the tail of any longer file already there.
        while (!cur.openWrite(files[i].path) || !cur.setSize(files[i].size)) ask(host, sysErr("cannot write " + files[i].path));
        curIdx = i;
      }
      long long w = cur.writeAt(p, k, in);
      if (w <= 0) { ask(host, sysErr("cannot write " + files[i].path)); continue; }
      p += w; n -= (size_t)w; pos += w;
    }
  }
  void read(u64 pos, u8* p, size_t n) {
    while (n) {
      size_t i = find(pos); u64 in = pos - files[i].start; size_t k = (size_t)std::min<u64>(n, files[i].size - in);
      if (i == curIdx) readAll(cur, p, k, in, files[i].path);
      else { File f; if (!f.openRead(files[i].path)) throw err(sysErr(files[i].path)); readAll(f, p, k, in, files[i].path); }
      p += k; n -= k; pos += k;
    }
  }
  void sync() { while (curIdx != SIZE_MAX && !cur.sync()) ask(host, sysErr("cannot write " + files[curIdx].path)); }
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
  Host& host; string archive; File in; Output out; State st; CLzmaDec dec; vector<u8> dic, head;
  vector<string> empties;
  u64 total = 0; u32 wantCrc = 0; string slot[2], doneFile;
  Unpacker(Host& h) : host(h), out(h) { memset(&st, 0, sizeof st); LzmaDec_CONSTRUCT(&dec) }
  ~Unpacker() { LzmaDec_FreeProbs(&dec, &g_alloc); }

  void openArchive() {
    if (!in.openRead(archive)) throw err(sysErr(archive));
    u8 h[14]; readAll(in, h, 14, 0, archive);
    if (memcmp(h, "RSUM1", 6)) throw err(archive + ": not an .rsm archive");
    u32 n, c; memcpy(&n, h + 6, 4); memcpy(&c, h + 10, 4);
    if (n < 21 || n > (64u << 20)) throw err(archive + ": damaged header");
    vector<u8> b(n); readAll(in, b.data(), n, 14, archive);
    if (crc32(0, b.data(), n) != c) throw err(archive + ": damaged header");
    if (st.headerCrc && st.headerCrc != c) throw err(archive + ": replaced by a different archive");
    st.headerCrc = c; head = b;
  }
  // Checks every name before anything is created on disk.
  void parseHeader(const string& dir, std::set<string>& used) {
    u32 count; memcpy(&total, &head[0], 8); memcpy(&wantCrc, &head[8], 4); memcpy(&count, &head[12], 4);
    size_t p = 21; u64 at = 0;
    for (u32 i = 0; i < count; i++) {
      if (p + 10 > head.size()) throw err("damaged file table");
      u16 nl; u64 sz; memcpy(&nl, &head[p], 2); memcpy(&sz, &head[p + 2], 8); p += 10;
      if (p + nl > head.size() || sz > total - at) throw err("damaged file table");
      string name((char*)&head[p], nl), walk = dir; p += nl;
      for (size_t a = 0; a <= name.size();) {
        size_t b = std::min(name.find('/', a), name.size()); string part = name.substr(a, b - a);
        if (!safeName(part) || (!a && foldName(part) == foldName(".resume"))) throw err("unsafe file name in archive: " + name);
        walk += "/" + part; a = b + 1;
        if (isLink(walk)) throw err("refusing to write through a link: " + walk);
      }
      if (!used.insert(foldName(name)).second) throw err("two files would have the same name: " + name);
      if (sz) out.files.push_back({dir + "/" + name, at, sz}); else empties.push_back(dir + "/" + name);
      at += sz;
    }
    if (at != total) throw err("damaged file table");
  }
  bool outputsPresent() {
    for (auto& e : empties) if (!pathExists(e)) return false;
    for (auto& f : out.files) { File x; u64 n; if (!x.openRead(f.path) || !x.size(n) || n != f.size) return false; }
    return true;
  }
  void createDirs() {
    for (auto& e : empties) {
      if (!makeDirs(e.substr(0, e.rfind('/')))) throw err(sysErr("cannot create folder for " + e));
      File f; if (!f.openWrite(e) || !f.setSize(0)) throw err(sysErr(e));
    }
    string last;
    for (auto& f : out.files) { string d = f.path.substr(0, f.path.rfind('/')); if (d != last && !makeDirs(d)) throw err(sysErr("cannot create folder " + d)); last = d; }
  }
  void initDecoder() {
    if (LzmaDec_AllocateProbs(&dec, &head[16], 5, &g_alloc) != SZ_OK) throw err("bad settings or not enough memory");
    if (dec.prop.dicSize > (1u << 30)) throw err("dictionary too large");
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
    File f; if (!f.openWrite(slot[st.seq & 1])) throw err(sysErr("cannot save progress"));
    for (size_t off = 0; off < b.size();) {
      long long w = f.writeAt(&b[off], b.size() - off, off);
      if (w <= 0) throw err(sysErr("cannot save progress"));
      off += (size_t)w;
    }
    if (!f.sync()) throw err(sysErr("cannot save progress"));
  }
  bool load() {
    vector<u8> best; State bs; bs.seq = 0;
    for (auto& s : slot) {
      File f; u64 n;
      if (!f.openRead(s) || !f.size(n) || n != slotSize()) continue;
      vector<u8> b(slotSize()); readAll(f, b.data(), b.size(), 0, s);
      u32 c; memcpy(&c, &b[b.size() - 4], 4); State t; memcpy(&t, b.data(), sizeof t);
      if (c != crc32(0, b.data(), b.size() - 4) || t.headerCrc != st.headerCrc || t.seq <= bs.seq) continue;
      bs = t; best.swap(b);
    }
    if (!bs.seq) return false;
    // Progress is only worth something if the files written so far are still there.
    for (auto& f : out.files) {
      if (f.start >= bs.outPos) break;
      File x; u64 n; if (!x.openRead(f.path) || !x.size(n) || n != f.size) { host.message("Some unpacked files are missing, starting again"); return false; }
    }
    st = bs; const u8* p = best.data() + sizeof st;
    memcpy(dec.probs, p, dec.numProbs * sizeof(CLzmaProb)); p += dec.numProbs * sizeof(CLzmaProb);
    memcpy(dic.data(), p, dic.size());
    dec.range = st.range; dec.code = st.code; dec.processedPos = st.processedPos; dec.checkDicSize = st.checkDicSize;
    for (int i = 0; i < 4; i++) dec.reps[i] = st.reps[i];
    dec.state = st.state; dec.remainLen = st.remainLen; dec.tempBufSize = st.tempBufSize; dec.dicPos = (SizeT)st.dicPos;
    memcpy(dec.tempBuf, st.tempBuf, sizeof st.tempBuf);
    return true;
  }
  void reserveSlots() {
    for (auto& s : slot) { File f; if (!f.openWrite(s) || !f.setSize(0) || !f.reserve(slotSize())) throw err(sysErr("cannot reserve space for progress")); }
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
        if (!in.isOpen()) openArchive();
        u32 h[2]; readAll(in, h, 8, st.inPos, archive);
        if (!h[0]) return false;
        if (h[0] > (16u << 20)) why = "damaged length";
        else {
          b.resize(h[0]); readAll(in, b.data(), h[0], st.inPos + 8, archive);
          if (crc32(0, b.data(), h[0]) == h[1]) return true;
          why = "damaged data";
        }
        why = archive + ": " + why + " at byte " + std::to_string(st.inPos);
      } catch (std::runtime_error& e) { why = e.what(); }
      in.close();   // so the file can be replaced while we wait
      ask(host, why + " (replace this file with a good copy)");
    }
  }
  void run(const string& path, const string& dir, std::set<string>& used) {
    archive = path; openArchive();
    char id[16]; snprintf(id, sizeof id, "%08x", st.headerCrc);
    string base = dir + "/.resume/" + path.substr(path.find_last_of("/\\") + 1) + "." + id;
    slot[0] = base + ".a"; slot[1] = base + ".b"; doneFile = base + ".done";
    parseHeader(dir, used); host.progress(0, total);
    if (pathExists(doneFile)) {
      if (outputsPresent()) { host.progress(total, total); host.message(path + ": already done, skipped"); return; }
      removeFile(doneFile);
    }
    initDecoder();
    if (load()) host.message(path + ": resuming at " + std::to_string(st.outPos) + " of " + std::to_string(total) + " bytes");
    else {
      auto check = [&](const string& f) { if (pathExists(f) && !host.overwrite(f)) throw err("not overwriting existing file " + f); };
      bool ours = pathExists(slot[0]) || pathExists(slot[1]);   // left by our own earlier attempt
      if (!ours) { for (auto& f : out.files) check(f.path); for (auto& e : empties) check(e); }
      st.inPos = 14 + head.size(); reserveSlots(); save();
      host.message(path + ": starting, " + std::to_string(total) + " bytes");
    }
    createDirs();
    vector<u8> b; u64 last = st.outPos; bool ended = false;
    while (readChunk(b)) {
      size_t off = 0;
      for (;;) {
        if (dec.dicPos == dec.dicBufSize) dec.dicPos = 0;
        SizeT from = dec.dicPos, len = b.size() - off; ELzmaStatus status;
        SizeT lim = std::min<SizeT>(dec.dicBufSize, from + (1 << 20));
        SRes r = LzmaDec_DecodeToDic(&dec, lim, &b[off], &len, LZMA_FINISH_ANY, &status);
        off += len; stage2(&dic[from], dec.dicPos - from);
        if (r != SZ_OK) throw err("LZMA data error");
        if (status == LZMA_STATUS_FINISHED_WITH_MARK) { ended = true; break; }
        if (off == b.size() && dec.dicPos < lim) break;
        if (off == b.size() && !len && dec.dicPos == from) break;
      }
      st.inPos += 8 + b.size();
      host.progress(st.outPos, total);
      if (host.stop) { save(); throw Stopped(); }
      if (host.pause) {
        save(); last = st.outPos; host.paused(true);
        while (host.pause && !host.stop) sleepMs(50);
        host.paused(false);
        if (host.stop) throw Stopped();
      }
      if (st.outPos - last >= host.every) { save(); last = st.outPos; }
      if (ended) break;
    }
    if (st.outPos != total || st.outCrc != wantCrc) throw err("final check failed: output does not match");
    out.sync();
    File f; if (!f.openWrite(doneFile) || !f.sync()) throw err(sysErr(doneFile));
    removeFile(slot[0]); removeFile(slot[1]);
    host.message(path + ": done, checksum OK");
  }
};

void unpackAll(const vector<string>& archives, const string& outDir, Host& host) {
  crcInit();
  if (!makeDirs(outDir) || !makeDir(outDir + "/.resume")) throw err(sysErr("cannot create " + outDir));
  if (isLink(outDir + "/.resume")) throw err("refusing to write through a link: " + outDir + "/.resume");
  File lock; if (!lock.openLock(outDir + "/.resume/lock")) throw err("another copy is already unpacking to this folder");
  std::set<string> used;   // names across all archives, so none replaces another's files
  for (auto& a : archives) { Unpacker u(host); u.run(a, outDir, used); }
}
