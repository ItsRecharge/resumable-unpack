// What the engine needs to know about an archive, whichever format it is.
#pragma once
#include <functional>
#include <string>
#include <vector>
#include "platform.h"
#include "stages.h"

struct Entry { std::string name; u64 size = 0; u32 crc = 0; bool isDir = false; };
struct Block {                    // files compressed together
  std::string method;             // FreeArc method; empty for .rsm
  u64 pos = 0, size = 0;          // place in the archive file
  std::vector<Entry> files;
};
struct Archive {
  bool rsm = false;
  u32 id = 0;                     // same for identical copies, different otherwise
  std::vector<Block> blocks;
  u8 props[5] = {0}; u32 totalCrc = 0;   // .rsm only
};
void readAll(File& f, void* buf, size_t n, u64 off, const std::string& what);
void parseRsm(File& f, const std::string& path, Archive& a);
void parseFreeArc(File& f, const std::string& path, Archive& a);
