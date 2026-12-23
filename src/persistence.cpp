#include "inference-ledger/persistence.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <unordered_set>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include "inference-ledger/codec.hpp"
#include "inference-ledger/config.hpp"

namespace iledger {

namespace {

struct Mix {
  std::uint64_t a = 0xCBF29CE484222325ULL;
  std::uint64_t b = 0x9E3779B97F4A7C15ULL;
  void feed(std::uint64_t v) {
    a ^= v + 0x9E3779B97F4A7C15ULL + (a << 6) + (a >> 2);
    b = (b ^ (v * 0x100000001B3ULL)) * 0x9E3779B97F4A7C15ULL;
  }
  void feed_bytes(const std::uint8_t* p, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) feed(static_cast<std::uint64_t>(p[i]));
  }
};

}  // namespace

std::string LedgerFingerprint::to_string() const {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string s;
  s.reserve(32);
  for (std::uint8_t b : bytes) {
    s.push_back(kHex[(b >> 4) & 0x0F]);
    s.push_back(kHex[b & 0x0F]);
  }
  return s;
}

LedgerFingerprint ledger_fingerprint(const std::vector<LedgerEntry>& entries) {
  Mix m;
  for (const auto& e : entries) {
    std::vector<std::uint8_t> frame;
    if (!encode_entry(e, frame)) {
      // Should never happen for a valid entry; feed empty to stay deterministic.
      m.feed(0xFFFFFFFFFFFFFFFFULL);
      continue;
    }
    m.feed_bytes(frame.data(), frame.size());
  }
  LedgerFingerprint fp;
  for (std::size_t i = 0; i < 8; ++i) fp.bytes[i] = static_cast<std::uint8_t>(m.a >> (56 - i * 8));
  for (std::size_t i = 0; i < 8; ++i) fp.bytes[8 + i] = static_cast<std::uint8_t>(m.b >> (56 - i * 8));
  return fp;
}

namespace {

std::vector<std::uint8_t> header(const LedgerId& id) {
  ByteWriter w;
  w.u64(kLedgerMagic);
  w.u32(kSchemaVersion);
  w.id(id);
  return w.data();
}

bool encode_all(const std::vector<LedgerEntry>& entries, std::vector<std::uint8_t>& out) {
  std::vector<std::uint8_t> frame;
  for (const auto& e : entries) {
    if (!encode_entry(e, frame)) return false;
    out.insert(out.end(), frame.begin(), frame.end());
  }
  return true;
}

// Writes the bytes and has them on disk before it returns true.
bool write_through(const std::string& path, const char* mode, const std::vector<std::uint8_t>& bytes) {
  std::FILE* f = std::fopen(path.c_str(), mode);
  if (!f) return false;
  bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size() && std::fflush(f) == 0;
#ifdef _WIN32
  ok = ok && _commit(_fileno(f)) == 0;
#else
  ok = ok && ::fsync(::fileno(f)) == 0;
#endif
  return std::fclose(f) == 0 && ok;
}

// Replaces the file only by a complete one.
bool replace_file(const std::string& path, const std::vector<std::uint8_t>& bytes) {
  static std::atomic<unsigned> serial{0};
#ifdef _WIN32
  const unsigned long pid = GetCurrentProcessId();
#else
  const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
  const std::string temp = path + "." + std::to_string(pid) + "." + std::to_string(++serial) + ".tmp";
  bool ok = write_through(temp, "wb", bytes);
#ifdef _WIN32
  // Somebody who is reading the previous file delays its replacement.
  for (int attempt = 0; ok && MoveFileExA(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) == 0; ++attempt) {
    const DWORD error = GetLastError();
    ok = attempt < 200 && (error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED);
    if (ok) Sleep(10);
  }
#else
  ok = ok && std::rename(temp.c_str(), path.c_str()) == 0;
#endif
  if (!ok) std::remove(temp.c_str());
  return ok;
}

// Whether the file is a header followed by whole frames, so that a record
// appended to it can be read back.
bool ends_with_a_whole_frame(const std::string& path, std::string& err) {
  std::ifstream in(path, std::ios::binary);
  std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const auto at = [&](std::size_t p) {
    return (static_cast<std::uint32_t>(data[p]) << 24) | (static_cast<std::uint32_t>(data[p + 1]) << 16) |
           (static_cast<std::uint32_t>(data[p + 2]) << 8) | static_cast<std::uint32_t>(data[p + 3]);
  };
  const std::size_t head = 8u + 4u + kIdentityBytes;
  if (data.size() < head || at(0) != static_cast<std::uint32_t>(kLedgerMagic >> 32) ||
      at(4) != static_cast<std::uint32_t>(kLedgerMagic)) {
    err = path + " is not a ledger file";
    return false;
  }
  if (at(8) != kSchemaVersion) { err = "unsupported version"; return false; }
  std::size_t pos = head;
  while (pos < data.size()) {
    if (data.size() - pos < 8u || data.size() - pos - 8u < at(pos)) {
      err = "the last record of " + path + " is cut off";
      return false;
    }
    pos += 8u + at(pos);
  }
  return true;
}

}  // namespace

bool LedgerStore::save_snapshot(const std::vector<LedgerEntry>& entries,
                                const LedgerId& ledger_id,
                                const std::string& path, std::string& err) {
  std::vector<std::uint8_t> bytes = header(ledger_id);
  if (!encode_all(entries, bytes)) { err = "entry failed to encode"; return false; }
  if (!replace_file(path, bytes)) { err = "cannot write " + path; return false; }
  return true;
}

bool LedgerStore::append_entries(const std::vector<LedgerEntry>& entries,
                                 const std::string& path, std::string& err) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const bool exists = fs::exists(path, ec) && !ec;
  const std::uint64_t size = exists ? fs::file_size(path, ec) : 0;
  if (ec) { err = "cannot open " + path; return false; }
  if (size == 0) {
    // Fresh file: the header carries the first entry's ledger id (or zero).
    return save_snapshot(entries, entries.empty() ? LedgerId{} : entries.front().ledger, path, err);
  }
  std::vector<std::uint8_t> bytes;
  if (!encode_all(entries, bytes)) { err = "entry failed to encode"; return false; }

  // A file of the size this process left behind has been checked already.
  static std::mutex mu;
  static std::map<std::string, std::uint64_t> checked;
  std::lock_guard<std::mutex> lk(mu);
  const auto known = checked.find(path);
  if ((known == checked.end() || known->second != size) && !ends_with_a_whole_frame(path, err)) return false;
  if (!write_through(path, "ab", bytes)) {
    err = "append write failed";
    // Whatever was written of the new records must not cut off later ones.
    fs::resize_file(path, size, ec);
    checked.erase(path);
    return false;
  }
  checked[path] = size + bytes.size();
  return true;
}

LoadResult LedgerStore::load(const std::string& path) {
  LoadResult res;
  std::ifstream in(path, std::ios::binary);
  if (!in) { res.reason = "cannot open " + path; return res; }
  std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());
  if (data.size() < 8u + 4u + kIdentityBytes) {
    res.reason = "file too small for header";
    return res;
  }

  std::uint64_t magic = 0;
  for (int i = 0; i < 8; ++i) magic = (magic << 8) | data[static_cast<std::size_t>(i)];
  if (magic != kLedgerMagic) { res.reason = "bad magic"; return res; }
  std::uint32_t ver = (static_cast<std::uint32_t>(data[8]) << 24) |
                      (static_cast<std::uint32_t>(data[9]) << 16) |
                      (static_cast<std::uint32_t>(data[10]) << 8) |
                      static_cast<std::uint32_t>(data[11]);
  if (ver != kSchemaVersion) { res.reason = "unsupported version"; return res; }
  res.ledger_id = LedgerId::from_bytes(data.data() + 12);

  std::size_t pos = 8u + 4u + kIdentityBytes;
  std::vector<LedgerEntry> seen;
  std::unordered_set<LedgerEntryId, Id128Hash<LedgerEntryIdTag>> ids;

  while (pos < data.size()) {
    if (data.size() - pos < 8u) {
      res.reason = "truncated frame header";
      return res;
    }
    const std::uint32_t len = (static_cast<std::uint32_t>(data[pos]) << 24) |
                              (static_cast<std::uint32_t>(data[pos + 1]) << 16) |
                              (static_cast<std::uint32_t>(data[pos + 2]) << 8) |
                              static_cast<std::uint32_t>(data[pos + 3]);
    if (static_cast<std::size_t>(len) + 8u > data.size() - pos) {
      res.reason = "truncated frame payload";
      return res;
    }
    LedgerEntry e;
    std::size_t consumed = 0;
    if (!decode_entry(data.data() + pos, data.size() - pos, e, consumed)) {
      res.reason = "corrupt frame or invalid record";
      return res;
    }
    if (consumed != static_cast<std::size_t>(len) + 8u) {
      res.reason = "frame length mismatch";
      return res;
    }
    if (!ids.insert(e.id).second) {
      res.reason = "duplicate entry id";
      return res;
    }
    seen.push_back(e);
    pos += consumed;
    ++res.frame_count;
  }

  // After the loop, pos == data.size(); no trailing garbage remains.
  res.entries = std::move(seen);
  res.fingerprint = ledger_fingerprint(res.entries);
  res.ok = true;
  res.reason = "loaded " + std::to_string(res.frame_count) + " frames";
  return res;
}

bool LedgerStore::replay_into(Ledger& out, const std::string& path,
                              std::string& err) {
  LoadResult res = load(path);
  if (!res.ok) { err = res.reason; return false; }
  for (const auto& e : res.entries) {
    const AppendResult ar = out.append(e);
    if (ar.status != AppendStatus::Accepted &&
        ar.status != AppendStatus::Duplicate) {
      err = std::string("replay rejected entry: ") + ar.reason;
      return false;
    }
  }
  return true;
}

LoadResult LedgerStore::recover(const std::string& path) {
  return load(path);
}

}  // namespace iledger
