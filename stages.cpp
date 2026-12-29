#include "stages.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include "lzma/LzmaDec.h"
#include "lzma/Bra.h"
#include "lzma/Ppmd8.h"
using std::string; using std::vector;

struct CrcTable {
  u32 t[8][256];
  CrcTable() {
    for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; t[0][i] = c; }
    for (int k = 1; k < 8; k++) for (int i = 0; i < 256; i++) t[k][i] = t[0][t[k-1][i] & 255] ^ (t[k-1][i] >> 8);
  }
};
u32 crc32(u32 crc, const u8* p, size_t n) {  // assumes little endian
  static const CrcTable T; const auto& t = T.t;
  crc = ~crc;
  for (; n >= 8; n -= 8, p += 8) {
    u32 a, b; memcpy(&a, p, 4); memcpy(&b, p + 4, 4); a ^= crc;
    crc = t[7][a & 255] ^ t[6][a >> 8 & 255] ^ t[5][a >> 16 & 255] ^ t[4][a >> 24]
        ^ t[3][b & 255] ^ t[2][b >> 8 & 255] ^ t[1][b >> 16 & 255] ^ t[0][b >> 24];
  }
  while (n--) crc = t[0][(crc ^ *p++) & 255] ^ (crc >> 8);
  return ~crc;
}

void Chain::connect(Sink* out) {
  for (size_t i = 0; i < stages.size(); i++) stages[i]->next = i + 1 < stages.size() ? stages[i + 1].get() : out;
  first = stages.empty() ? out : stages[0].get();
}

// ---- LZMA ----
static void* szAlloc(ISzAllocPtr, size_t n) { return malloc(n); }
static void szFree(ISzAllocPtr, void* p) { free(p); }
static const ISzAlloc g_alloc = { szAlloc, szFree };

struct Lzma : Stage {
  CLzmaDec d; vector<u8> dic; u8 wrapped = 0, ended = 0;
  Lzma(const u8 props[5]) {
    LzmaDec_CONSTRUCT(&d)
    if (LzmaDec_AllocateProbs(&d, props, 5, &g_alloc) != SZ_OK) throw std::runtime_error("bad LZMA settings or not enough memory");
    try { dic.resize(std::max<size_t>(d.prop.dicSize, 1 << 16)); } catch (...) { LzmaDec_FreeProbs(&d, &g_alloc); throw; }
    d.dic = dic.data(); d.dicBufSize = dic.size(); LzmaDec_Init(&d);
  }
  ~Lzma() { LzmaDec_FreeProbs(&d, &g_alloc); }
  void write(const u8* p, size_t n) override {
    while (!ended) {
      if (d.dicPos == d.dicBufSize) { d.dicPos = 0; wrapped = 1; }
      SizeT from = d.dicPos, len = n, lim = std::min<SizeT>(d.dicBufSize, from + (1 << 20)); ELzmaStatus status;
      SRes r = LzmaDec_DecodeToDic(&d, lim, p, &len, LZMA_FINISH_ANY, &status);
      p += len; n -= len;
      if (d.dicPos > from) next->write(&dic[from], d.dicPos - from);
      if (r != SZ_OK) throw DataError("the compressed data is damaged");
      if (status == LZMA_STATUS_FINISHED_WITH_MARK) ended = 1;
      else if (!n && d.dicPos < lim) return;
    }
  }
  void finish() override { if (!ended) throw DataError("the compressed data ends too early"); next->finish(); }
  u64 stateSize() override { return dic.size() + d.numProbs * sizeof(CLzmaProb) + 128; }
  template <class F> void fields(F f) {
    f(wrapped); f(ended); f(d.range); f(d.code); f(d.processedPos); f(d.checkDicSize); for (auto& x : d.reps) f(x);
    f(d.state); f(d.remainLen); f(d.tempBufSize); for (auto& x : d.tempBuf) f(x);
  }
  void save(StateWriter& w) override {
    fields([&](auto& v) { w.put(v); }); w.put<u64>(d.dicPos);
    w.bytes(d.probs, d.numProbs * sizeof(CLzmaProb));
    w.bytes(dic.data(), wrapped ? dic.size() : d.dicPos);
  }
  void load(StateReader& r) override {
    fields([&](auto& v) { r.get(v); }); u64 pos; r.get(pos);
    if (pos > dic.size() || d.tempBufSize > sizeof d.tempBuf) throw std::runtime_error("bad saved state");
    d.dicPos = (SizeT)pos;
    r.bytes(d.probs, d.numProbs * sizeof(CLzmaProb));
    r.bytes(dic.data(), wrapped ? dic.size() : d.dicPos);
  }
};
std::unique_ptr<Stage> makeLzma(const u8 props[5]) { return std::unique_ptr<Stage>(new Lzma(props)); }

// ---- Long-range repeats in .rsm: copies come straight from the output ----
struct Repeats : Stage {
  ReadBack back; u64 pos = 0, src = 0; u32 len = 0; u8 hdr[13], have = 0;
  Repeats(ReadBack b) : back(b) {}
  void emit(const u8* p, size_t n) { next->write(p, n); pos += n; }
  void write(const u8* p, size_t n) override {
    while (n) {
      if (have < 13) {
        size_t k = std::min<size_t>(13 - have, n); memcpy(hdr + have, p, k); have += (u8)k; p += k; n -= k;
        if (have < 13) return;
        memcpy(&len, hdr + 1, 4); memcpy(&src, hdr + 5, 8);
        if (hdr[0] > 1) throw DataError("bad data in the repeat stage");
        if (hdr[0] == 1) {
          if (src > pos || len > pos - src) throw DataError("bad repeat");
          vector<u8> b(std::min<size_t>(len, 1 << 20));
          while (len) { size_t k2 = std::min<size_t>(len, b.size()); back(src, b.data(), k2); emit(b.data(), k2); src += k2; len -= (u32)k2; }
        }
      } else { size_t k = std::min<size_t>(len, n); emit(p, k); p += k; n -= k; len -= (u32)k; }
      if (have == 13 && !len) have = 0;
    }
  }
  void finish() override { if (have) throw DataError("the compressed data ends too early"); next->finish(); }
  u64 stateSize() override { return 64; }
  void save(StateWriter& w) override { w.put(pos); w.put(src); w.put(len); w.bytes(hdr, 13); w.put(have); }
  void load(StateReader& r) override { r.get(pos); r.get(src); r.get(len); r.bytes(hdr, 13); r.get(have); }
};
std::unique_ptr<Stage> makeRepeats(ReadBack b) { return std::unique_ptr<Stage>(new Repeats(b)); }

// ---- FreeArc filters ----
static u32 le32(const u8* p) { u32 v; memcpy(&v, p, 4); return v; }

// Collects one whole record at a time; what has arrived so far is part of the state.
struct Records : Stage {
  vector<u8> in; u64 need = 4;
  // Looks at a complete run of `need` bytes. Raises `need` for more, or uses the record and sets the next need.
  virtual bool record() = 0;       // true when the record was used up
  void write(const u8* p, size_t n) override {
    while (n) {
      size_t k = (size_t)std::min<u64>(need - in.size(), n); in.insert(in.end(), p, p + k); p += k; n -= k;
      while (in.size() == need) if (record()) { in.clear(); need = 4; }
    }
  }
  void save(StateWriter& w) override { w.put(need); w.buffer(in); }
  void load(StateReader& r) override { r.get(need); r.buffer(in); }
};

// rep: matches at long distances, against a ring holding the last `size` bytes.
struct Rep : Records {
  vector<u8> ring; u64 pos = 0; u8 started = 0, ended = 0; bool isLast; ReadBack back; u64 expect;
  Rep(u64 size, bool last, ReadBack b) : isLast(last), back(b), expect(size) {}
  void put(const u8* p, size_t n) {
    while (n) { size_t at = (size_t)(pos % ring.size()), k = std::min(n, ring.size() - at); memcpy(&ring[at], p, k); next->write(&ring[at], k); p += k; n -= k; pos += k; }
  }
  void copy(size_t off, size_t n) {
    if (!off || off > ring.size() || off > pos) throw DataError("the compressed data is damaged");
    while (n) {
      size_t at = (size_t)(pos % ring.size()), from = (size_t)((pos - off) % ring.size());
      size_t k = std::min(n, ring.size() - std::max(at, from));
      if (off >= k && (at >= from + k || from >= at + k)) memcpy(&ring[at], &ring[from], k);
      else for (size_t i = 0; i < k; i++) ring[at + i] = ring[from + i];
      next->write(&ring[at], k); n -= k; pos += k;
    }
  }
  bool record() override {
    if (!started) {
      u32 size = le32(in.data());
      if (size > (2047u << 20)) throw DataError("the compressed data is damaged");
      ring.resize(size); started = 1; return true;
    }
    if (ended) throw DataError("unexpected data after the end");
    if (need == 4) { u32 n = le32(in.data()); if (!n) { ended = 1; return true; } if (n < 8 || n > (1u << 30)) throw DataError("the compressed data is damaged"); need = 4 + (u64)n; return false; }
    const u8* p = in.data() + 4; size_t left = in.size() - 4; u32 num = le32(p);
    if (ring.empty() || (u64)num * 12 + 8 > left) throw DataError("the compressed data is damaged");
    const u8 *lens = p + 4, *offs = lens + 4 * (size_t)num, *lits = offs + 4 * (size_t)num, *data = lits + 4 * ((size_t)num + 1);
    left -= (size_t)num * 12 + 8;
    for (u32 i = 0;; i++) {
      u32 n = le32(lits + 4 * (size_t)i); if (n > left) throw DataError("the compressed data is damaged");
      put(data, n); data += n; left -= n;
      if (i == num) break;
      copy(le32(offs + 4 * (size_t)i), le32(lens + 4 * (size_t)i));
    }
    return true;
  }
  void finish() override { if (!in.empty() || (started && !ended)) throw DataError("the compressed data ends too early"); next->finish(); }
  u64 stateSize() override { return (isLast ? 0 : expect) + (9u << 20); }
  // As the last stage its ring is a copy of the output, so it need not be saved.
  void save(StateWriter& w) override {
    Records::save(w); w.put(started); w.put(ended); w.put(pos); w.put<u64>(ring.size());
    if (!isLast) w.bytes(ring.data(), (size_t)std::min<u64>(pos, ring.size()));
  }
  void load(StateReader& r) override {
    Records::load(r); u64 n; r.get(started); r.get(ended); r.get(pos); r.get(n);
    if (n > (2047u << 20)) throw std::runtime_error("bad saved state");
    ring.resize((size_t)n); u64 have = std::min<u64>(pos, n);
    if (!isLast) { r.bytes(ring.data(), (size_t)have); return; }
    for (u64 q = pos - have; q < pos;) { size_t at = (size_t)(q % n), k = (size_t)std::min<u64>(pos - q, n - at); back(q, &ring[at], k); q += k; }
  }
};

// delta: tables of numbers stored as differences between rows.
struct Delta : Records {
  bool record() override {
    if (need == 4) { need = 8; return false; }
    u32 size = le32(in.data()), tab = le32(in.data() + 4);
    if (need == 8) {
      if (size > (1u << 30) || tab > (1u << 28) || tab % 4) throw DataError("the compressed data is damaged");
      need = 8 + 3 * (u64)tab + size; if (need > 8) return false;
    }
    const u8* t = in.data() + 8; u8* p = in.data() + 8 + 3 * (size_t)tab; size_t left = size;
    for (u32 i = 0; i < tab; i += 4) {
      u32 skip = le32(t + i), type = le32(t + tab + i), rows = le32(t + 2 * (size_t)tab + i); bool fixed[32]; int n = 0, nf = 0;
      for (; type > 1; type >>= 1) { fixed[n] = type & 1; nf += fixed[n++]; }
      if (skip > left || (u64)n * rows > left - skip) throw DataError("the compressed data is damaged");
      p += skip; size_t bytes = (size_t)n * rows; left -= skip + bytes;
      if (nf && nf < n) {   // columns that hardly change were stored apart from the rest
        vector<u8> tmp(p, p + bytes); const u8 *a = tmp.data(), *b = a + (size_t)nf * rows; u8* q = p;
        for (u32 r = 0; r < rows; r++) for (int k = 0; k < n; k++) *q++ = fixed[k] ? *a++ : *b++;
      }
      for (size_t o = n; o < bytes; o += n) {
        int carry = 0;
        for (int k = 0; k < n; k++) if (fixed[k]) carry = 0; else { int s = p[o + k] + p[o + k - n] + carry; p[o + k] = (u8)s; carry = s >> 8; }
      }
      p += bytes;
    }
    if (size) next->write(in.data() + 8 + 3 * (size_t)tab, size);
    return true;
  }
  void finish() override { if (!in.empty()) throw DataError("the compressed data ends too early"); next->finish(); }
  u64 stateSize() override { return 9u << 20; }
};

// exe: jump and call targets in x86 programs. FreeArc treats a final piece of
// 5 bytes or less specially, so its 256 KiB buffering has to be matched.
struct Exe : Stage {
  vector<u8> buf; u32 pos = 0, mask = 0;
  Exe() { x86_Convert_Init(mask) }
  void run() {
    size_t k = buf.size() <= 5 ? buf.size() : x86_Convert(buf.data(), buf.size(), pos, &mask, 0);
    pos += (u32)k; if (k) next->write(buf.data(), k);
    buf.erase(buf.begin(), buf.begin() + k);
  }
  void write(const u8* p, size_t n) override {
    while (n) { size_t k = std::min<size_t>(n, (256 << 10) - buf.size()); buf.insert(buf.end(), p, p + k); p += k; n -= k; if (buf.size() == 256 << 10) run(); }
  }
  void finish() override { while (!buf.empty()) run(); next->finish(); }
  u64 stateSize() override { return (256 << 10) + 64; }
  void save(StateWriter& w) override { w.buffer(buf); w.put(pos); w.put(mask); }
  void load(StateReader& r) override { r.buffer(buf); r.get(pos); r.get(mask); }
};

// Blocks that are decoded in memory as a whole: a length, then the data. A
// negative length marks a block stored as it is.
struct Blocks : Records {
  u64 limit; vector<u8> out;
  Blocks(u64 blockSize) : limit(blockSize) {}
  virtual void decode(const u8* p, size_t n) = 0;    // fills `out`, at most `limit` bytes
  bool record() override {
    int32_t len = (int32_t)le32(in.data()); u64 n = len < 0 ? 0 - (int64_t)len : len;
    if (need == 4 && n) { if (n > limit) throw DataError("the compressed data is damaged"); need = 4 + n; in.reserve((size_t)need); return false; }
    if (len < 0) next->write(in.data() + 4, (size_t)n);
    else { out.clear(); decode(in.data() + 4, (size_t)n); if (!out.empty()) next->write(out.data(), out.size()); }
    return true;
  }
  void finish() override { if (!in.empty()) throw DataError("the compressed data ends too early"); next->finish(); }
  u64 stateSize() override { return limit + 64; }
};

// dict: frequent words replaced by one or two bytes. Each block starts with its words.
struct Dict : Blocks {
  using Blocks::Blocks;
  void decode(const u8* p, size_t n) override {
    const u8* end = p + n; vector<u8> text; struct Word { u32 at, len; }; Word one[256] = {}; vector<Word> two(65536, Word{0, 0}); bool pair[256];
    auto get = [&]() -> u8 { if (p == end) throw DataError("the compressed data is damaged"); return *p++; };
    for (int i = 0; i < 256; i++) { one[i].len = get(); pair[i] = one[i].len == 1; }   // 1: first byte of a pair
    for (int i = 0; i < 256; i++) if (pair[i]) for (int j = 0; j < 256; j++) two[i * 256 + j].len = get();
    for (int i = 0; i < 256; i++) if (!pair[i]) { one[i].at = (u32)text.size(); for (u32 k = 0; k < one[i].len; k++) text.push_back(get()); }
    u8 sep = get(); size_t prev = SIZE_MAX;
    for (int i = 0; i < 256; i++) if (pair[i]) for (int j = 0; j < 256; j++) {   // each begins like the one before it
      Word& w = two[i * 256 + j]; u32 shared = w.len; w.at = (u32)text.size();
      if (shared && prev == SIZE_MAX) throw DataError("the compressed data is damaged");
      for (u32 k = 0; k < shared; k++) { u8 c = text[prev + k]; text.push_back(c); }
      for (u8 c; (c = get()) != sep;) text.push_back(c);
      w.len = (u32)text.size() - w.at; prev = w.at;
    }
    u8 prefix = get(); pair[prefix] = true;   // marks a byte that stands for itself
    for (int j = 0; j < 256; j++) { two[prefix * 256 + j] = {(u32)text.size(), 1}; text.push_back((u8)j); }
    while (p < end) {
      u8 c = *p++; const Word* w = &one[c];
      if (pair[c]) w = &two[c * 256 + get()];
      else if (!w->len) { if (out.size() == limit) throw DataError("the compressed data is damaged"); out.push_back(c); continue; }
      if (w->len > limit - out.size()) throw DataError("the compressed data is damaged");
      out.insert(out.end(), text.begin() + w->at, text.begin() + w->at + w->len);
    }
  }
};

// lzp: a flag byte says "copy from where these last 4 bytes were seen before".
// Copy lengths are read backwards from the end of the block.
struct Lzp : Blocks {
  u32 minLen, minFar, bits; u64 farAway;
  Lzp(u64 blockSize, u32 len, u32 hashBits, u64 barrier, u32 farLen) : Blocks(blockSize), minLen(len), minFar(farLen), bits(hashBits), farAway(barrier) {}
  void decode(const u8* p, size_t n) override {
    if (n < 13 || limit < 13) throw DataError("the compressed data is damaged");
    const u8 *end = p + n; out.resize((size_t)limit); u8* o = out.data(); size_t at = 12, most = out.size();
    const u32 mask = (1u << bits) - 1; vector<u32> seen((size_t)1 << bits, 5); u32 gap = 1, wait = 1;
    auto slot = [&](size_t q) { u32 c = le32(o + q - 4); return (c + 5 * (c >> 17 | c << 15) + 3 * le32(o + q - 5)) & mask; };
    memcpy(o, p, 12); p += 12;
    do {
      u32 h = slot(at); size_t from = seen[h];
      if (!--wait) { seen[h] = (u32)at; wait = gap; }
      u8 c = *p++;
      if (c != 0xB5 || le32(o + at - 4) != le32(o + from - 4) || (p < end ? *--end : throw DataError("the compressed data is damaged")) == 255) {
        if (at == most) throw DataError("the compressed data is damaged");
        o[at++] = c; continue;
      }
      seen[h] = (u32)at; if (at - from > (u64)(gap + 1) << bits && gap < 7) gap++;
      u64 len = (at - from > farAway ? minFar : minLen) - 1;
      while (!*end) { if (p >= end) throw DataError("the compressed data is damaged"); len += 254; end--; }
      len += *end; if (len > most - at) throw DataError("the compressed data is damaged");
      for (u32 k = 2 * gap + 2; len; len--) { if (!--k) { k = 2 * gap + 1; seen[slot(at)] = (u32)at; } o[at++] = o[from++]; }
    } while (p < end);
    out.resize(at);
  }
};

// ppmd: PPMd variant I. The decoder pulls its input, so it only runs while
// there is more waiting than a single byte of output could use.
struct Ppmd : Stage {
  struct Source { IByteIn vt; const u8 *p, *end; u32 over; } src;
  CPpmd8 m; vector<u8> in; u8 started = 0, ended = 0; u64 most;
  static_assert(sizeof(void*) == 8, "saved positions need a 64-bit build");
  static Byte read(IByteInPtr p) { Source* s = (Source*)(void*)p; if (s->p < s->end) return *s->p++; s->over++; return 0; }
  Ppmd(u32 order, u32 mem, u32 restore, u64 mostState) : most(mostState) {
    memset(&m, 0, sizeof m); Ppmd8_Construct(&m); src.vt.Read = read; src.p = src.end = nullptr; src.over = 0; m.Stream.In = &src.vt;
    if (!Ppmd8_Alloc(&m, mem, &g_alloc)) throw std::runtime_error("not enough memory: ppmd needs " + std::to_string(mem >> 20) + " MB");
    Ppmd8_Init(&m, order, restore);
  }
  ~Ppmd() { Ppmd8_Free(&m, &g_alloc); }
  void run(size_t spare) {
    enum { N = 1 << 16 }; u8 b[N]; size_t n = 0; src.p = in.data(); src.end = src.p + in.size();
    while (!ended && (size_t)(src.end - src.p) >= spare) {
      if (!started) { if (!Ppmd8_Init_RangeDec(&m)) throw DataError("the compressed data is damaged"); started = 1; }
      int c = Ppmd8_DecodeSymbol(&m);
      if (c == PPMD8_SYM_END) { ended = 1; break; }
      if (c < 0) throw DataError("the compressed data is damaged");
      if (src.over) throw DataError("the compressed data ends too early");
      b[n++] = (u8)c; if (n == N) { next->write(b, n); n = 0; }
    }
    if (n) next->write(b, n);
    in.erase(in.begin(), in.begin() + (src.p - in.data()));
  }
  void write(const u8* p, size_t n) override { if (ended) return; in.insert(in.end(), p, p + n); run(1024); }
  void finish() override { run(0); if (!ended) throw DataError("the compressed data ends too early"); next->finish(); }
  u64 stateSize() override { return std::min<u64>(most, m.Size) + sizeof m + 4096; }
  // The model's memory has two gaps that hold nothing; those are left out.
  template <class F> void memory(F f) { f(m.Base, m.Text); f(m.UnitsStart, m.LoUnit); f(m.HiUnit, m.Base + m.AlignOffset + m.Size); }
  template <class F> static void pointers(CPpmd8& c, F f) { f(c.MinContext); f(c.MaxContext); f(c.FoundState); f(c.LoUnit); f(c.HiUnit); f(c.Text); f(c.UnitsStart); }
  void save(StateWriter& w) override {
    CPpmd8 c = m; c.Base = nullptr; c.Stream.In = nullptr;
    pointers(c, [&](auto& p) { u64 at = p ? (u64)((Byte*)p - m.Base) : ~0ull; w.put(at); p = nullptr; });
    w.put(c); w.put(started); w.put(ended); w.buffer(in);
    memory([&](Byte* a, Byte* z) { w.bytes(a, z - a); });
  }
  void load(StateReader& r) override {
    u64 at[7]; r.bytes(at, sizeof at); CPpmd8 c; r.get(c); u64 all = (u64)m.AlignOffset + m.Size; int i = 0; bool ok = c.Size == m.Size && c.AlignOffset == m.AlignOffset && c.MaxOrder == m.MaxOrder && c.RestoreMethod == m.RestoreMethod;
    pointers(c, [&](auto& p) { u64 v = at[i++]; ok = ok && (v <= all || !~v); p = ok && ~v ? (typename std::remove_reference<decltype(p)>::type)(void*)(m.Base + v) : nullptr; });
    if (!ok || !c.Text || c.Text > c.UnitsStart || c.UnitsStart > c.LoUnit || c.LoUnit > c.HiUnit) throw std::runtime_error("bad saved state");
    c.Base = m.Base; c.Stream.In = &src.vt; m = c;
    r.get(started); r.get(ended); r.buffer(in);
    memory([&](Byte* a, Byte* z) { r.bytes(a, z - a); });
  }
};

// "64mb", "497kb", "244b", or a bare power of two.
static bool parseSize(const string& s, u64& v, bool bare) {
  size_t i = 0; v = 0;
  while (i < s.size() && s[i] >= '0' && s[i] <= '9' && v < (1ull << 40)) v = v * 10 + (s[i++] - '0');
  if (!i) return false;
  string u = s.substr(i);
  if (u.empty()) { if (!bare || v > 40) return false; v = 1ull << v; return true; }
  if (u == "b") return true;
  int sh = u == "k" || u == "kb" ? 10 : u == "m" || u == "mb" ? 20 : u == "g" || u == "gb" ? 30 : 0;
  v <<= sh; return sh;
}
static vector<string> split(const string& s, char c) {
  vector<string> r; size_t a = 0, b;
  while ((b = s.find(c, a)) != string::npos) { r.push_back(s.substr(a, b - a)); a = b + 1; }
  r.push_back(s.substr(a)); return r;
}
static bool number(const string& s, size_t from) { return s.size() > from && s.find_first_not_of("0123456789", from) == string::npos; }

static bool lzmaProps(const vector<string>& a, u8 out[5]) {
  u64 dic = 64 << 20, v; int lc = 3, lp = 0, pb = 2;
  static const char* ignore[] = {"fastest", "fast", "normal", "max", "ultra", "bt2", "bt3", "bt4", "ht4", "hc4"};
  for (size_t i = 1; i < a.size(); i++) {
    const string& s = a[i]; string h = s.substr(0, 2);
    if (std::find(std::begin(ignore), std::end(ignore), s) != std::end(ignore)) continue;
    if ((h == "lc" || h == "lp" || h == "pb") && number(s, 2) && s.size() == 3) { (h == "lc" ? lc : h == "lp" ? lp : pb) = s[2] - '0'; continue; }
    if ((h == "fb" || h == "mc") && number(s, 2)) continue;
    if (s[0] == 'a' && number(s, 1)) continue;
    if (s[0] == 'h' && parseSize(s.substr(1), v, true)) continue;
    if (s[0] == 'd' && parseSize(s.substr(1), v, true)) { dic = v; continue; }
    if (number(s, 0)) continue;
    if (parseSize(s, v, false)) { dic = v; continue; }
    return false;
  }
  if (lc > 8 || lp > 4 || pb > 4 || dic > 0xFFFFFFFFull) return false;
  out[0] = (u8)((pb * 5 + lp) * 9 + lc); u32 d = (u32)dic; memcpy(out + 1, &d, 4);
  return true;
}

static u32 value(const string& s) { return (u32)strtoul(s.c_str(), nullptr, 10); }
static bool percent(const string& s) { return s.size() > 1 && s.back() == '%' && number(s.substr(0, s.size() - 1), 0); }
static const u64 kMaxBlock = 2047u << 20;

static bool makeDict(const vector<string>& a, bool make, u64 total, std::unique_ptr<Stage>& s) {
  u64 block = 64 << 20, v;
  for (size_t i = 1; i < a.size(); i++) {   // the rest only matters when compressing
    const string& p = a[i];
    if (p == "p" || p == "f" || percent(p) || number(p, 0) || (p.find_first_of("clmsr") == 0 && number(p, 1))) continue;
    if (!parseSize(p[0] == 'b' ? p.substr(1) : p, v, p[0] == 'b')) return false;
    block = v;
  }
  if (!block || block > kMaxBlock) return false;
  if (make) s.reset(new Dict(std::min(block, total)));
  return true;
}
static bool makeLzp(const vector<string>& a, bool make, u64 total, std::unique_ptr<Stage>& s) {
  u64 block = 8 << 20, barrier = 0x7FFFFFFF, v; u32 len = 64, bits = 18, farLen = 32;
  for (size_t i = 1; i < a.size(); i++) {
    const string& p = a[i];
    if (percent(p)) continue;
    if (number(p, 0)) len = value(p);
    else if (p[0] == 'l' && number(p, 1)) len = value(p.substr(1));
    else if (p[0] == 'h' && number(p, 1)) bits = value(p.substr(1));
    else if (p[0] == 's' && number(p, 1)) farLen = value(p.substr(1));
    else if (p[0] == 'd' && parseSize(p.substr(1), v, true)) barrier = v;
    else if (parseSize(p[0] == 'b' ? p.substr(1) : p, v, p[0] == 'b')) block = v;
    else return false;
  }
  if (!block || block > kMaxBlock || !len || !farLen || len > kMaxBlock || farLen > kMaxBlock || !bits || bits > 28) return false;
  if (make) s.reset(new Lzp(std::min(block, total), len, bits, barrier, farLen));
  return true;
}
static bool makePpmd(const vector<string>& a, bool make, u64 total, std::unique_ptr<Stage>& s) {
  u64 mem = 48 << 20, v; u32 order = 10, restore = 0;
  for (size_t i = 1; i < a.size(); i++) {
    string p = a[i]; if (p.compare(0, 3, "mem") == 0) p = p.substr(2);
    if (number(p, 0)) order = value(p);
    else if (p == "r") restore = 1;
    else if (p[0] == 'r' && number(p, 1)) restore = value(p.substr(1));
    else if (p[0] == 'o' && number(p, 1)) order = value(p.substr(1));
    else if (parseSize(p[0] == 'm' ? p.substr(1) : p, v, p[0] == 'm')) mem = v;
    else return false;
  }
  // Mode 2 differs between versions of PPMd, so it is not attempted.
  if (order < 2 || order > PPMD8_MAX_ORDER || restore > 1 || mem < (1 << 11) || mem > 0xFFFFFFFFu - 12 * 3) return false;
  if (make) s.reset(new Ppmd(order, (u32)mem, restore, (total + 4096) * 16 * (order + 2)));
  return true;
}

bool makeFreeArc(const string& method, u64 size0, ReadBack back, Chain* chain, string& missing) {
  // Upper limit for what passes between stages: filters can add a little to the final size.
  u64 total = size0 + size0 / 8 + (1 << 20);
  vector<string> parts = split(method, '+'); missing.clear();
  auto want = [&](const string& p) { if (missing.find(p) == string::npos) missing += (missing.empty() ? "" : ", ") + p; };
  // The method lists stages as they were applied, so decode from the right.
  for (size_t i = parts.size(); i-- > 0;) {
    vector<string> a = split(parts[i], ':'); const string& n = a[0]; u8 props[5]; u64 size = 64 << 20;
    bool last = i == 0; std::unique_ptr<Stage> s;
    if (n == "storing" || n == "tempfile") continue;
    if (n == "lzma" && lzmaProps(a, props)) { if (chain) s = makeLzma(props); }
    else if (n == "rep") { for (size_t k = 1; k < a.size(); k++) { u64 v; if (parseSize(a[k][0] == 'b' ? a[k].substr(1) : a[k], v, false)) { size = v; break; } } if (chain) s.reset(new Rep(size, last, back)); }
    else if (n == "dict" && makeDict(a, chain, total, s)) {}
    else if (n == "lzp" && makeLzp(a, chain, total, s)) {}
    else if (n == "ppmd" && makePpmd(a, chain, total, s)) {}
    else if (n == "delta") { if (chain) s.reset(new Delta); }
    else if (n == "exe") { if (chain) s.reset(new Exe); }
    else { size_t cut = n.find('/'); string base = n.substr(0, cut);
      want(base.compare(0, 3, "aes") == 0 || base.compare(0, 8, "blowfish") == 0 || base.compare(0, 7, "serpent") == 0 || base.compare(0, 7, "twofish") == 0 ? "encryption (" + base + ")" : n == "lzma" || n == "dict" || n == "lzp" || n == "ppmd" ? parts[i] : n); continue; }
    if (chain) chain->stages.push_back(std::move(s));
  }
  return missing.empty();
}
