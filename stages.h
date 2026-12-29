// Decompression stages. Data is pushed through a chain of them, and every
// stage can write out its complete state and later carry on from it.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;

uint32_t crc32(uint32_t crc, const u8* p, size_t n);

// The compressed data does not make sense, or the result fails its checksum.
struct DataError : std::runtime_error { using std::runtime_error::runtime_error; };

struct StateWriter {
  virtual ~StateWriter() {}
  virtual void bytes(const void* p, size_t n) = 0;
  template <class T> void put(const T& v) { bytes(&v, sizeof v); }
  void buffer(const std::vector<u8>& b) { put<u64>(b.size()); if (!b.empty()) bytes(b.data(), b.size()); }
};
struct StateReader {
  virtual ~StateReader() {}
  virtual void bytes(void* p, size_t n) = 0;
  template <class T> void get(T& v) { bytes(&v, sizeof v); }
  void buffer(std::vector<u8>& b) { u64 n; get(n); if (n > (4ull << 30)) throw std::runtime_error("bad saved state"); b.resize((size_t)n); if (n) bytes(b.data(), b.size()); }
};

struct Sink { virtual ~Sink() {} virtual void write(const u8* p, size_t n) = 0; virtual void finish() {} };
struct Stage : Sink {
  Sink* next = nullptr;
  virtual void save(StateWriter& w) = 0;
  virtual void load(StateReader& r) = 0;
  virtual u64 stateSize() = 0;       // the most save() should need
};

// Reads back what the final stage has already produced; 0 is its first byte.
typedef std::function<void(u64 pos, u8* p, size_t n)> ReadBack;

struct Chain {
  std::vector<std::unique_ptr<Stage>> stages;   // in decoding order
  Sink* first = nullptr;
  void connect(Sink* out);
  void save(StateWriter& w) { for (auto& s : stages) s->save(w); }
  void load(StateReader& r) { for (auto& s : stages) s->load(r); }
  u64 stateSize() { u64 n = 0; for (auto& s : stages) n += s->stateSize(); return n; }
};

std::unique_ptr<Stage> makeLzma(const u8 props[5]);
std::unique_ptr<Stage> makeRepeats(ReadBack back);           // second stage of .rsm

// Builds the chain for a FreeArc method such as "rep:64mb+exe+delta+lzma:16mb".
// `size` is how much the whole chain should produce.
// Names what is missing and returns false if any part is unsupported.
bool makeFreeArc(const std::string& method, u64 size, ReadBack back, Chain* chain, std::string& missing);
