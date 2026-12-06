// schat wire protocol: one message per line, fields separated by TAB.
// TAB, LF, CR and backslash inside a field are escaped (\t \n \r \\).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace schat {

constexpr const char* kVersion = "2.0.0";
constexpr int kProtocolVersion = 1;
constexpr uint16_t kDefaultPort = 6969;      // TCP chat port
constexpr uint16_t kDiscoveryPort = 6970;    // UDP discovery port
constexpr size_t kMaxLine = 16u * 1024 * 1024;  // longest line accepted at all
constexpr size_t kMaxFile = 8u * 1024 * 1024;   // largest file for /send
constexpr size_t kMaxText = 2000;               // chat message, bytes of UTF-8
constexpr size_t kMaxTopic = 300;
constexpr size_t kMaxReason = 200;              // away / part / quit reasons
constexpr size_t kMaxFileName = 200;
constexpr size_t kMaxPendingFiles = 5;          // offers a client holds before ignoring more
constexpr size_t kMaxPendingBytes = 32u * 1024 * 1024;
constexpr const char* kDefaultRoom = "#lobby";

std::string escapeField(const std::string& s);
std::string unescapeField(const std::string& s);
std::string encode(const std::vector<std::string>& fields);  // adds '\n'
std::vector<std::string> decode(const std::string& line);    // line w/o '\n'

bool validNick(const std::string& n);
bool validRoom(const std::string& r);
std::string normalizeRoom(std::string r);  // "Foo" -> "#foo"
std::string lower(std::string s);          // ASCII only, locale independent

// Makes untrusted text safe to print: removes terminal control characters
// (C0, DEL, C1, bidi overrides, line separators), turns tabs into spaces and
// replaces invalid UTF-8 with U+FFFD.
std::string sanitizeText(const std::string& s);
// Cuts to at most maxBytes without splitting a UTF-8 sequence.
std::string truncateUtf8(const std::string& s, size_t maxBytes);
// Decodes the code point at s[i] and advances i (invalid input -> U+FFFD).
uint32_t nextCodePoint(const std::string& s, size_t& i);
int codePointWidth(uint32_t cp);  // terminal columns: 0, 1 or 2
size_t displayWidth(const std::string& s);

std::string base64Encode(const std::string& data);
bool base64Decode(const std::string& in, std::string& out);

// Accumulates bytes from a stream socket and splits them into lines.
// Linear time however the input is chunked.
class LineBuffer {
 public:
  void append(const char* data, size_t len);
  bool next(std::string& line);
  size_t pending() const { return buf_.size() - start_; }
  bool overflow() const { return pending() > kMaxLine; }

 private:
  std::string buf_;
  size_t start_ = 0;    // first byte not yet returned
  size_t scanned_ = 0;  // bytes after start_ already searched for '\n'
};

int64_t nowMs();
int64_t nowSec();
std::string clockStr(int64_t epochSec);     // "14:03"
std::string dateTimeStr(int64_t epochSec);  // "2026-11-25 14:03:07"
std::string humanSize(uint64_t bytes);

}  // namespace schat
