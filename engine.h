// The unpacking engine, with no user interface of its own.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

struct Stopped {};

// What the engine asks of whichever interface is running it.
struct Host {
  std::atomic<bool> stop{false};    // save, then leave
  std::atomic<bool> pause{false};   // save, then wait
  uint64_t every = 64ull << 20;     // output bytes between saves
  virtual ~Host() {}
  virtual void message(const std::string& text) = 0;
  virtual void progress(uint64_t done, uint64_t total) = 0;
  virtual void paused(bool on) = 0;
  // Return true to try again. The decoder is still intact in memory.
  virtual bool problem(const std::string& why) = 0;
  // The output folder already holds this file and there is no saved progress.
  virtual bool overwrite(const std::string& path) = 0;
};

// Throws Stopped if stopped with progress saved, std::exception on failure.
void unpackAll(const std::vector<std::string>& archives, const std::string& outDir, Host& host);
