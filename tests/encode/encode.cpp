// Makes ppmd, lzp and dict data for the tests. Not part of the programs.
//   encode ppmd ORDER BYTES RESTORE IN OUT
//   encode lzp BLOCK MINLEN HASHBITS BARRIER FARLEN IN OUT
//   encode dict BLOCK IN OUT
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "../../lzma/Ppmd8.h"
typedef uint8_t u8; typedef uint32_t u32; typedef uint64_t u64; typedef std::vector<u8> Bytes;

static void* szAlloc(ISzAllocPtr, size_t n) { return malloc(n); }
static void szFree(ISzAllocPtr, void* p) { free(p); }
struct Dest { IByteOut vt; Bytes b; };
static void put(IByteOutPtr p, Byte c) { ((Dest*)(void*)p)->b.push_back(c); }

static Bytes ppmd(const Bytes& in, u32 order, u32 mem, u32 restore) {
  static const ISzAlloc a = {szAlloc, szFree}; Dest d; d.vt.Write = put; static CPpmd8 m; Ppmd8_Construct(&m);
  if (!Ppmd8_Alloc(&m, mem, &a)) exit(1);
  m.Stream.Out = &d.vt; Ppmd8_Init_RangeEnc(&m) Ppmd8_Init(&m, order, restore);
  for (u8 c : in) Ppmd8_EncodeSymbol(&m, c);
  Ppmd8_EncodeSymbol(&m, -1); Ppmd8_Flush_RangeEnc(&m); Ppmd8_Free(&m, &a);
  return d.b;
}

static u32 le32(const u8* p) { u32 v; memcpy(&v, p, 4); return v; }
static Bytes lzp(const u8* s, size_t n, u32 minLen, u32 bits, u64 barrier, u32 farLen) {
  Bytes out, tail; if (n < 32) return out;
  u32 gap = 1, wait = 1; std::vector<u32> seen((size_t)1 << bits, 5); size_t at = 12; out.assign(s, s + 12);
  auto slot = [&](size_t q) { u32 c = le32(s + q - 4); return (c + 5 * (c >> 17 | c << 15) + 3 * le32(s + q - 5)) & ((1u << bits) - 1); };
  while (at < n) {
    u32 h = slot(at); size_t from = seen[h], len = 0; if (!--wait) { seen[h] = (u32)at; wait = gap; }
    bool same = le32(s + at - 4) == le32(s + from - 4); u32 need = at - from > barrier ? farLen : minLen;
    if (same) while (at + len < n && s[at + len] == s[from + len]) len++;
    if (!same || len < need) { if (same && s[at] == 0xB5) tail.push_back(255); out.push_back(s[at++]); continue; }
    seen[h] = (u32)at; if (at - from > (u64)(gap + 1) << bits && gap < 7) gap++;
    out.push_back(0xB5); size_t rest = len - need; for (; rest >= 254; rest -= 254) tail.push_back(0);
    tail.push_back((u8)(rest + 1));
    for (u32 k = 2 * gap + 2; len; len--) { if (!--k) { k = 2 * gap + 1; seen[slot(at)] = (u32)at; } at++; }
  }
  out.insert(out.end(), tail.rbegin(), tail.rend()); return out;
}

static Bytes dict(const u8* s, size_t n) {
  std::map<std::string, u64> count; u64 chars[256] = {};
  auto letter = [](u8 c) { return (c | 32) >= 'a' && (c | 32) <= 'z'; };
  auto word = [&](size_t i) { size_t z = i; while (z < n && z - i < 200 && letter(s[z])) z++; return std::string((const char*)s + i, z - i); };
  for (size_t i = 0; i < n;) { std::string w = word(i); if (w.size() > 1) count[w]++; for (size_t k = 0; k < std::max<size_t>(1, w.size()); k++) chars[s[i++]]++; }
  std::vector<std::pair<u64, std::string>> best; for (auto& x : count) best.push_back({x.second * x.first.size(), x.first});
  std::sort(best.rbegin(), best.rend());
  int order[256]; for (int i = 0; i < 256; i++) order[i] = i;
  std::stable_sort(order, order + 256, [&](int a, int b) { return chars[a] < chars[b]; });
  // The rarest bytes become codes: one escape, 3 for pairs, 12 for single words.
  u8 prefix = (u8)order[0], sep = 0; bool taken[256] = {}; std::vector<int> pairs(order + 1, order + 4), ones(order + 4, order + 16);
  std::sort(pairs.begin(), pairs.end()); for (int i = 0; i < 16; i++) taken[order[i]] = true;
  std::map<std::string, std::string> code; std::string text[256]; size_t b = 0;
  for (int c : ones) if (b < best.size()) { text[c] = best[b++].second; code[text[c]] = std::string(1, (char)c); }
  std::vector<std::string> two; while (b < best.size() && two.size() < 768) two.push_back(best[b++].second);
  std::sort(two.begin(), two.end()); two.resize(768);
  Bytes out(256), body;
  for (int c = 0; c < 256; c++) out[c] = (u8)text[c].size();
  for (int c : pairs) out[c] = 1;
  std::string prev;
  for (size_t i = 0; i < two.size(); i++) {
    size_t k = 0; while (k < prev.size() && k < two[i].size() && prev[k] == two[i][k]) k++;
    out.push_back((u8)k); body.insert(body.end(), two[i].begin() + k, two[i].end()); body.push_back(sep); prev = two[i];
    if (!two[i].empty()) code[two[i]] = std::string(1, (char)pairs[i / 256]) + (char)(i % 256);
  }
  for (int c = 0; c < 256; c++) out.insert(out.end(), text[c].begin(), text[c].end());
  out.push_back(sep); out.insert(out.end(), body.begin(), body.end()); out.push_back(prefix);
  for (size_t i = 0; i < n;) {
    std::string w = word(i); auto f = code.find(w);
    if (f != code.end()) { out.insert(out.end(), f->second.begin(), f->second.end()); i += w.size(); continue; }
    for (size_t k = 0; k < std::max<size_t>(1, w.size()); k++, i++) { if (taken[s[i]]) out.push_back(prefix); out.push_back(s[i]); }
  }
  return out;
}

int main(int c, char** v) {
  auto num = [&](int i) { return (u32)strtoul(v[i], nullptr, 10); };
  if (c < 5) return 1;
  std::string kind = v[1]; Bytes in, out; u8 b[1 << 16]; size_t n; FILE* f = fopen(v[c - 2], "rb"); if (!f) return 1;
  while ((n = fread(b, 1, sizeof b, f))) in.insert(in.end(), b, b + n);
  fclose(f);
  if (kind == "ppmd" && c == 7) out = ppmd(in, num(2), num(3), num(4));
  else if ((kind == "lzp" && c == 9) || (kind == "dict" && c == 5)) for (size_t i = 0, k; i < in.size(); i += k) {
    k = std::min<size_t>(num(2), in.size() - i); Bytes x = kind == "dict" ? dict(&in[i], k) : lzp(&in[i], k, num(3), num(4), num(5), num(6));
    bool stored = x.empty() || x.size() >= k; int32_t len = stored ? -(int32_t)k : (int32_t)x.size(); const u8* p = stored ? &in[i] : x.data();
    fprintf(stderr, "%s", stored ? "stored " : "packed ");
    out.insert(out.end(), (u8*)&len, (u8*)&len + 4); out.insert(out.end(), p, p + (stored ? k : x.size()));
  } else return 1;
  f = fopen(v[c - 1], "wb"); if (!f || fwrite(out.data(), 1, out.size(), f) != out.size() || fclose(f)) return 1;
}
