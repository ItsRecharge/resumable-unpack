#include "engine.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <set>
#include "archive.h"
using std::string; using std::vector;

static std::runtime_error err(const string& s) { return std::runtime_error(s); }
static string sysErr(const string& what) { return what + ": " + lastError(); }
static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static void ask(Host& host, const string& why) { if (host.stop || !host.problem(why) || host.stop) throw Stopped(); }

// All extracted files, seen as one long stream. Checks each file as it completes.
struct Output : Sink {
  struct F { string path; u64 start, size; u32 crc; };
  Host& host; vector<F> files; File cur; size_t curIdx = SIZE_MAX;
  bool perFile = true; u64 pos = 0; u32 crc = 0;
  Output(Host& h) : host(h) {}
  size_t find(u64 at) {
    size_t lo = 0, hi = files.size();
    while (hi - lo > 1) { size_t m = (lo + hi) / 2; if (files[m].start <= at) lo = m; else hi = m; }
    return lo;
  }
  u64 total() { return files.empty() ? 0 : files.back().start + files.back().size; }
  void write(const u8* p, size_t n) override {
    if (n > total() - pos) throw DataError("the archive holds more data than it should");
    while (n) {
      size_t i = find(pos); const F& f = files[i]; u64 in = pos - f.start; size_t k = (size_t)std::min<u64>(n, f.size - in);
      if (i != curIdx) {
        sync(); curIdx = SIZE_MAX;
        // Setting the size drops the tail of any longer file already there.
        while (!cur.openWrite(f.path) || !cur.setSize(f.size)) ask(host, sysErr("cannot write " + f.path));
        curIdx = i;
      }
      long long w = cur.writeAt(p, k, in);
      if (w <= 0) { ask(host, sysErr("cannot write " + f.path)); continue; }
      crc = crc32(crc, p, (size_t)w); p += w; n -= (size_t)w; pos += w;
      if (perFile && pos == f.start + f.size) { if (crc != f.crc) throw DataError(f.path + " fails its checksum"); crc = 0; }
    }
  }
  void read(u64 at, u8* p, size_t n) {
    while (n) {
      size_t i = find(at); u64 in = at - files[i].start; size_t k = (size_t)std::min<u64>(n, files[i].size - in);
      if (i == curIdx) readAll(cur, p, k, in, files[i].path);
      else { File f; if (!f.openRead(files[i].path)) throw err(sysErr(files[i].path)); readAll(f, p, k, in, files[i].path); }
      p += k; n -= k; at += k;
    }
  }
  void sync() { while (curIdx != SIZE_MAX && !cur.sync()) ask(host, sysErr("cannot write " + files[curIdx].path)); }
};

// A save file: this header, then the engine's position, then every stage's state.
struct SaveHead { u32 magic, id, crc, pad; u64 len, seq; };
static const u32 kMagic = 0x33565352;   // "RSV3"

struct Saver : StateWriter {
  Host& host; File& f; u64 off = sizeof(SaveHead); u32 crc = 0;
  Saver(Host& h, File& x) : host(h), f(x) {}
  void bytes(const void* v, size_t n) override {
    const u8* p = (const u8*)v; crc = crc32(crc, p, n); raw(p, n, off); off += n;
  }
  void raw(const u8* p, size_t n, u64 at) {
    while (n) { long long w = f.writeAt(p, n, at); if (w <= 0) { ask(host, sysErr("cannot save progress")); continue; } p += w; n -= (size_t)w; at += w; }
  }
};
struct Loader : StateReader {
  File& f; u64 off = sizeof(SaveHead), end; Loader(File& x, u64 len) : f(x), end(off + len) {}
  void bytes(void* p, size_t n) override { if (n > end - off) throw err("bad saved state"); readAll(f, p, n, off, "saved progress"); off += n; }
};

struct Unpacker {
  Host& host; string path; File in; Archive arc; Output out; Chain chain;
  vector<string> empties, dirs; vector<u64> blockStart;   // where each block's output begins
  size_t block = 0; u64 inPos = 0, seq = 0;               // inPos counts from the start of the block
  string slot[2], doneFile; double lastSave = 0, saveCost = 0; u64 lastOut = 0;
  bool resumed = false, skipped = false;                  // resumed: this block's state came from a save file
  Unpacker(Host& h) : host(h), out(h) {}

  void openArchive() {
    if (!in.openRead(path)) throw err(sysErr(path));
    Archive a; u8 h[6] = {0}; u64 n; if (in.size(n) && n >= 6) readAll(in, h, 6, 0, path);
    if (!memcmp(h, "RSUM1", 6)) parseRsm(in, path, a); else parseFreeArc(in, path, a);
    if (arc.id && arc.id != a.id) throw err(path + ": replaced by a different archive");
    if (!arc.id) arc = std::move(a);
  }
  // Settles what to do about unsupported parts before anything is unpacked.
  void checkMethods() {
    vector<Block> keep; string missing; size_t files = 0;
    for (auto& b : arc.blocks) {
      string m; if (arc.rsm || makeFreeArc(b.method, 0, nullptr, nullptr, m)) { keep.push_back(b); continue; }
      files += b.files.size(); if (missing.find(m) == string::npos) missing += (missing.empty() ? "" : ", ") + m;
    }
    if (missing.empty()) return;
    string why = path + " needs " + missing + ", which is not supported yet. " + (keep.empty() ? "Nothing in it can be unpacked." : std::to_string(files) + " of its files would be left out.");
    if (keep.empty() || !host.skip(why)) throw err(why);
    arc.blocks = keep; skipped = true;
  }
  // Checks every name before anything is created on disk.
  void plan(const string& dir, std::set<string>& used) {
    u64 at = 0; out.perFile = !arc.rsm;
    for (auto& b : arc.blocks) {
      blockStart.push_back(at);
      for (auto& e : b.files) {
        string walk = dir;
        for (size_t a = 0; a <= e.name.size();) {
          size_t z = std::min(e.name.find('/', a), e.name.size()); string part = e.name.substr(a, z - a);
          if (!safeName(part) || (!a && foldName(part) == foldName(".resume"))) throw err("unsafe file name in archive: " + e.name);
          walk += "/" + part; a = z + 1;
          if (isLink(walk)) throw err("refusing to write through a link: " + walk);
        }
        if (e.isDir) { if (e.size) throw err(path + ": damaged file list"); dirs.push_back(walk); continue; }
        if (!used.insert(foldName(e.name)).second) throw err("two files would have the same name: " + e.name);
        if (!e.size) { empties.push_back(walk); continue; }
        if (e.size > (1ull << 62) - at) throw err(path + ": damaged file list");
        out.files.push_back({walk, at, e.size, e.crc}); at += e.size;
      }
    }
    blockStart.push_back(at);
  }
  bool outputsPresent() {
    for (auto& e : empties) if (!pathExists(e)) return false;
    for (auto& d : dirs) if (!pathExists(d)) return false;
    for (auto& f : out.files) if (!hasSize(f)) return false;
    return true;
  }
  static bool hasSize(const Output::F& f) { File x; u64 n; return x.openRead(f.path) && x.size(n) && n == f.size; }
  void createDirs() {
    for (auto& d : dirs) if (!makeDirs(d)) throw err(sysErr("cannot create folder " + d));
    string last; auto parent = [&](const string& f) { string d = f.substr(0, f.rfind('/')); if (d != last && !makeDirs(d)) throw err(sysErr("cannot create folder " + d)); last = d; };
    for (auto& e : empties) { parent(e); File f; if (!f.openWrite(e) || !f.setSize(0)) throw err(sysErr(e)); }
    for (auto& f : out.files) parent(f.path);
  }

  void buildChain(size_t i) {
    chain = Chain(); u64 base = blockStart[i]; ReadBack back = [this, base](u64 at, u8* p, size_t n) { out.read(base + at, p, n); }; string m;
    if (arc.rsm) { chain.stages.push_back(makeLzma(arc.props)); chain.stages.push_back(makeRepeats(back)); }
    else makeFreeArc(arc.blocks[i].method, blockStart[i + 1] - base, back, &chain, m);
    chain.connect(&out);
  }
  void startBlock(size_t i) {
    chain = Chain();   // free the old one's memory first
    block = i; inPos = 0; resumed = false; out.pos = blockStart[i]; if (out.perFile || !i) out.crc = 0;
    if (i < arc.blocks.size()) buildChain(i);
  }

  // Two files written in turn: a crash mid-save spoils one at most. Space for
  // both is claimed at the start, so a full disk should not block a save.
  void save() {
    out.sync(); double t = now(); seq++;
    File f; while (!f.openWrite(slot[seq & 1])) ask(host, sysErr("cannot save progress"));
    SaveHead h = {0, arc.id, 0, 0, 0, seq}; Saver s(host, f); s.raw((u8*)&h, sizeof h, 0);   // void the old save first
    s.put<u64>(block); s.put(inPos); s.put(out.pos); s.put(out.crc); s.put<u8>(skipped); chain.save(s);
    h.magic = kMagic; h.crc = s.crc; h.len = s.off - sizeof h; s.raw((u8*)&h, sizeof h, 0);
    while (!f.sync()) ask(host, sysErr("cannot save progress"));
    lastSave = now(); saveCost = lastSave - t; lastOut = out.pos;
  }
  bool saveDue() {
    if (host.every) return out.pos - lastOut >= host.every;
    return now() - lastSave >= std::max(5.0, saveCost * 20);
  }
  bool load() {
    struct Found { u64 seq, len; string s; }; vector<Found> found;
    for (auto& s : slot) {
      File f; SaveHead h; u64 n;
      if (!f.openRead(s) || !f.size(n) || n < sizeof h) continue;
      readAll(f, &h, sizeof h, 0, s);
      if (h.magic != kMagic || h.id != arc.id || h.len > n - sizeof h) continue;
      u32 c = 0; vector<u8> b(1 << 20);
      for (u64 o = 0; o < h.len;) { size_t k = (size_t)std::min<u64>(b.size(), h.len - o); readAll(f, b.data(), k, sizeof h + o, s); c = crc32(c, b.data(), k); o += k; }
      if (c == h.crc) found.push_back({h.seq, h.len, s});
    }
    std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) { return a.seq > b.seq; });
    for (auto& x : found) {
      File f; if (!f.openRead(x.s)) continue;
      Loader r(f, x.len); u64 b, ip, op; u32 c; u8 sk; r.get(b); r.get(ip); r.get(op); r.get(c); r.get(sk);
      if (b > arc.blocks.size() || op > out.total() || (sk != 0) != skipped) continue;
      // Progress is only worth something if the files written so far are still there.
      for (auto& o : out.files) { if (o.start >= op) break; if (!hasSize(o)) { host.message("Some unpacked files are missing, starting again"); return false; } }
      startBlock((size_t)b); inPos = ip; out.pos = op; out.crc = c; if (b < arc.blocks.size()) chain.load(r);
      seq = x.seq; resumed = ip > 0; lastSave = now(); lastOut = op;
      return true;
    }
    return false;
  }
  void reserve() {
    u64 most = 0; for (size_t i = 0; i < arc.blocks.size(); i++) { buildChain(i); most = std::max(most, chain.stateSize()); }
    chain = Chain();
    for (auto& s : slot) { File f; if (!f.openWrite(s) || !f.setSize(0) || !f.reserve(sizeof(SaveHead) + 64 + most)) { string e = sysErr("cannot reserve space for progress"); f.close(); removeFile(slot[0]); removeFile(slot[1]); throw err(e); } }
  }

  // .rsm data carries its own checksums, so damage is caught before it reaches
  // a decoder and the state stays good. FreeArc data does not: see run().
  bool readChunk(vector<u8>& b, u64& used) {
    const Block& k = arc.blocks[block];
    for (;;) {
      string why;
      try {
        if (!in.isOpen()) openArchive();
        if (!arc.rsm) {
          b.resize((size_t)std::min<u64>(64 << 10, k.size - inPos)); used = b.size(); if (b.empty()) return false;
          readAll(in, b.data(), b.size(), k.pos + inPos, path); return true;
        }
        u32 h[2]; readAll(in, h, 8, k.pos + inPos, path); used = 8 + (u64)h[0];
        if (!h[0]) return false;
        if (h[0] > (16u << 20)) why = "damaged length";
        else {
          b.resize(h[0]); readAll(in, b.data(), h[0], k.pos + inPos + 8, path);
          if (crc32(0, b.data(), h[0]) == h[1]) return true;
          why = "damaged data";
        }
        why = path + ": " + why + " at byte " + std::to_string(k.pos + inPos);
      } catch (std::runtime_error& e) { why = e.what(); }
      in.close();   // so the file can be replaced while we wait
      ask(host, why + " (replace this file with a good copy)");
    }
  }
  void runBlock() {
    vector<u8> b; u64 used;
    while (readChunk(b, used)) {
      chain.first->write(b.data(), b.size()); inPos += used;
      host.progress(out.pos, out.total());
      if (host.stop) { save(); throw Stopped(); }
      if (host.pause) {
        save(); host.paused(true);
        while (host.pause && !host.stop) sleepMs(50);
        host.paused(false);
        if (host.stop) throw Stopped();
      }
      if (saveDue()) save();
    }
    chain.first->finish();
    if (out.pos != blockStart[block + 1]) throw DataError("the archive holds less data than it should");
    if (arc.rsm && out.crc != arc.totalCrc) throw DataError("the final checksum does not match");
  }
  // Damage in FreeArc data shows up only after decoding, so the newest save may
  // already contain some. If carrying on from a save fails, distrust it and redo
  // the block from its beginning, which always starts clean.
  void recover(const string& why) {
    if (resumed) { host.message("Saved progress may include damaged data, redoing this part from its start"); startBlock(block); save(); return; }
    size_t b = block; in.close();
    ask(host, path + " is damaged: " + why + " (replace this file with a good copy)");
    if (!load() || block != b) startBlock(b);
  }
  void run(const string& file, const string& dir, std::set<string>& used) {
    path = file; openArchive(); checkMethods(); plan(dir, used);
    char id[16]; snprintf(id, sizeof id, "%08x", arc.id);
    string base = dir + "/.resume/" + path.substr(path.find_last_of("/\\") + 1) + "." + id;
    slot[0] = base + ".a"; slot[1] = base + ".b"; doneFile = base + ".done";
    host.progress(0, out.total());
    if (pathExists(doneFile)) {
      if (outputsPresent()) { host.progress(out.total(), out.total()); host.message(path + ": already done, skipped"); return; }
      removeFile(doneFile);
    }
    if (load()) host.message(path + ": resuming at " + std::to_string(out.pos) + " of " + std::to_string(out.total()) + " bytes");
    else {
      auto check = [&](const string& f) { if (pathExists(f) && !host.overwrite(f)) throw err("not overwriting existing file " + f); };
      bool ours = pathExists(slot[0]) || pathExists(slot[1]);   // left by our own earlier attempt
      if (!ours) { for (auto& f : out.files) check(f.path); for (auto& e : empties) check(e); }
      reserve(); startBlock(0); save();
      host.message(path + ": starting, " + std::to_string(out.total()) + " bytes");
    }
    createDirs();
    while (block < arc.blocks.size()) {
      try { runBlock(); startBlock(block + 1); }
      catch (DataError& e) { recover(e.what()); }
    }
    out.sync();
    File f; if (!f.openWrite(doneFile) || !f.sync()) throw err(sysErr(doneFile));
    removeFile(slot[0]); removeFile(slot[1]);
    host.progress(out.total(), out.total());
    host.message(path + (skipped ? ": done except for unsupported files, checksums OK" : ": done, checksum OK"));
  }
};

void unpackAll(const vector<string>& archives, const string& outDir, Host& host) {
  if (!makeDirs(outDir) || !makeDir(outDir + "/.resume")) throw err(sysErr("cannot create " + outDir));
  if (isLink(outDir + "/.resume")) throw err("refusing to write through a link: " + outDir + "/.resume");
  File lock; if (!lock.openLock(outDir + "/.resume/lock")) throw err("another copy is already unpacking to this folder");
  std::set<string> used;   // names across all archives, so none replaces another's files
  for (auto& a : archives) { Unpacker u(host); u.run(a, outDir, used); }
}
