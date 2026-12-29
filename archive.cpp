#include "archive.h"
#include <algorithm>
#include <cstring>
using std::string; using std::vector;
static std::runtime_error err(const string& s) { return std::runtime_error(s); }

void readAll(File& f, void* buf, size_t n, u64 off, const string& what) {
  for (u8* p = (u8*)buf; n;) {
    long long r = f.readAt(p, n, off);
    if (r < 0) throw err(what + ": " + lastError());
    if (!r) throw err(what + ": file is too short");
    p += r; n -= (size_t)r; off += r;
  }
}

void parseRsm(File& f, const string& path, Archive& a) {
  u8 h[14]; readAll(f, h, 14, 0, path);
  u32 n; memcpy(&n, h + 6, 4); memcpy(&a.id, h + 10, 4);
  if (n < 21 || n > (64u << 20)) throw err(path + ": damaged header");
  vector<u8> b(n); readAll(f, b.data(), n, 14, path);
  if (crc32(0, b.data(), n) != a.id) throw err(path + ": damaged header");
  u64 total, sum = 0; u32 count; memcpy(&total, &b[0], 8); memcpy(&a.totalCrc, &b[8], 4); memcpy(&count, &b[12], 4); memcpy(a.props, &b[16], 5);
  a.rsm = true; a.blocks.resize(1); Block& k = a.blocks[0]; k.pos = 14 + (u64)n; u64 end; k.size = f.size(end) ? end - k.pos : 0;
  size_t p = 21;
  for (u32 i = 0; i < count; i++) {
    if (p + 10 > n) throw err(path + ": damaged file table");
    u16 nl; Entry e; memcpy(&nl, &b[p], 2); memcpy(&e.size, &b[p + 2], 8); p += 10;
    if (p + nl > n || e.size > total - sum) throw err(path + ": damaged file table");
    e.name.assign((char*)&b[p], nl); p += nl; sum += e.size; k.files.push_back(e);
  }
  if (sum != total) throw err(path + ": damaged file table");
}

// Reads FreeArc's control data: variable-length numbers and zero-ended strings.
struct Cursor {
  const vector<u8>& b; size_t p = 0; const string& path;
  Cursor(const vector<u8>& v, const string& s) : b(v), path(s) {}
  const u8* take(size_t n) { if (n > b.size() - p) throw err(path + ": damaged file list"); p += n; return b.data() + p - n; }
  u64 num() {   // the count of low 1 bits in the first byte gives the extra bytes
    u8 c = *take(1); int k = 0; while (k < 8 && (c >> k & 1)) k++;
    u64 v = 0; const u8* q = take(k);
    if (k == 8) { memcpy(&v, q, 8); return v; }
    memcpy(&v, q, k); return v << (7 - k) | c >> (k + 1);
  }
  size_t count() { u64 n = num(); if (n > b.size()) throw err(path + ": damaged file list"); return (size_t)n; }
  u32 u4() { u32 v; memcpy(&v, take(4), 4); return v; }
  string str() { const u8* s = b.data() + p; const void* e = p < b.size() ? memchr(s, 0, b.size() - p) : nullptr; if (!e) throw err(path + ": damaged file list"); size_t n = (const u8*)e - s; p += n + 1; return string((const char*)s, n); }
};
struct Memory : Sink { vector<u8> b; u64 most; void write(const u8* p, size_t n) override { if (n > most - b.size()) throw DataError("too much data"); b.insert(b.end(), p, p + n); } };

static vector<u8> control(File& f, const string& path, const string& method, u64 pos, u64 orig, u64 comp, u32 crc) {
  if (orig > (1u << 30) || comp > (1u << 30)) throw err(path + ": damaged file list");
  string missing; if (!makeFreeArc(method, orig, nullptr, nullptr, missing)) throw err(path + ": the file list itself uses " + missing + ", which is not supported");
  Memory out; out.most = orig; Chain c; makeFreeArc(method, orig, [&](u64 q, u8* p, size_t n) { memcpy(p, &out.b[(size_t)q], n); }, &c, missing); c.connect(&out);
  vector<u8> in((size_t)comp); readAll(f, in.data(), in.size(), pos, path);
  try { c.first->write(in.data(), in.size()); c.first->finish(); } catch (DataError&) { throw err(path + ": damaged file list"); }
  if (out.b.size() != orig || crc32(0, out.b.data(), out.b.size()) != crc) throw err(path + ": damaged file list");
  return std::move(out.b);
}

void parseFreeArc(File& f, const string& path, Archive& a) {
  u64 size; if (!f.size(size)) throw err(path + ": " + lastError());
  vector<u8> tail((size_t)std::min<u64>(size, 4096)); readAll(f, tail.data(), tail.size(), size - tail.size(), path);
  // The file ends with the footer block and then its description.
  size_t at = tail.size();
  for (size_t i = tail.size() >= 8 ? tail.size() - 7 : 0; i-- > 0;) if (!memcmp(&tail[i], "ArC\1", 4)) { at = i; break; }
  if (at == tail.size()) throw err(path + ": not a supported archive, or its end is missing");
  vector<u8> d(tail.begin() + at, tail.end() - 4); u32 want; memcpy(&want, tail.data() + tail.size() - 4, 4);
  if (crc32(0, d.data(), d.size()) != want) throw err(path + ": the end of the archive is damaged");
  u64 dpos = size - tail.size() + at;
  Cursor c(d, path); c.take(4); u64 type = c.num(); string method = c.str(); u64 orig = c.num(), comp = c.num(); u32 crc = c.u4();
  if (type != 4 || comp > dpos) throw err(path + ": the end of the archive is damaged");
  u64 fpos = dpos - comp; vector<u8> foot = control(f, path, method, fpos, orig, comp, crc);
  a.id = crc32(crc32(0, foot.data(), foot.size()), (const u8*)&size, 8);
  Cursor ft(foot, path);
  for (size_t n = ft.count(); n--;) {
    type = ft.num(); method = ft.str(); u64 back = ft.num(); orig = ft.num(); comp = ft.num(); crc = ft.u4();
    if (back > fpos || comp > back) throw err(path + ": damaged file list");
    if (type != 3) continue;
    u64 pos = fpos - back; vector<u8> dir = control(f, path, method, pos, orig, comp, crc);
    Cursor q(dir, path); size_t nb = q.count(), nf = 0; vector<size_t> per(nb); vector<Block> bl(nb);
    for (auto& x : per) { x = q.count(); nf += x; if (nf > dir.size()) throw err(path + ": damaged file list"); }
    for (auto& b : bl) b.method = q.str();
    for (auto& b : bl) { u64 o = q.num(); if (o > pos) throw err(path + ": damaged file list"); b.pos = pos - o; }
    for (auto& b : bl) { b.size = q.num(); if (b.size > pos - b.pos) throw err(path + ": damaged file list"); }
    vector<string> dirs(q.count()); for (auto& s : dirs) { s = q.str(); std::replace(s.begin(), s.end(), '\\', '/'); }
    vector<Entry> e(nf); for (auto& x : e) x.name = q.str();
    for (auto& x : e) { u64 i = q.num(); if (i >= dirs.size()) throw err(path + ": damaged file list"); if (!dirs[(size_t)i].empty()) x.name = dirs[(size_t)i] + (x.name.empty() ? "" : "/" + x.name); }
    for (auto& x : e) x.size = q.num();
    q.take(4 * nf);   // times
    for (auto& x : e) x.isDir = *q.take(1);
    for (auto& x : e) x.crc = q.u4();
    size_t i = 0; for (size_t k = 0; k < nb; k++) { bl[k].files.assign(e.begin() + i, e.begin() + i + per[k]); i += per[k]; a.blocks.push_back(std::move(bl[k])); }
  }
}
