#include "protocol.h"

#include <chrono>
#include <cstdio>
#include <ctime>

namespace schat {

std::string escapeField(const std::string& s) {
  std::string o;
  o.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '\\': o += "\\\\"; break;
      case '\t': o += "\\t"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      default: o += c;
    }
  }
  return o;
}

std::string unescapeField(const std::string& s) {
  std::string o;
  o.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      char n = s[++i];
      o += n == 't' ? '\t' : n == 'n' ? '\n' : n == 'r' ? '\r' : n;
    } else {
      o += s[i];
    }
  }
  return o;
}

std::string encode(const std::vector<std::string>& fields) {
  std::string o;
  for (size_t i = 0; i < fields.size(); ++i) {
    if (i) o += '\t';
    o += escapeField(fields[i]);
  }
  o += '\n';
  return o;
}

std::vector<std::string> decode(const std::string& line) {
  std::vector<std::string> out;
  size_t start = 0, end = line.size();
  if (end && line[end - 1] == '\r') --end;
  while (true) {
    size_t p = line.find('\t', start);
    if (p == std::string::npos || p >= end) {
      out.push_back(unescapeField(line.substr(start, end - start)));
      break;
    }
    out.push_back(unescapeField(line.substr(start, p - start)));
    start = p + 1;
  }
  return out;
}

static bool isDigit(unsigned char c) { return c >= '0' && c <= '9'; }
static bool isLowerAscii(unsigned char c) { return c >= 'a' && c <= 'z'; }
static bool isAlnumAscii(unsigned char c) { return isDigit(c) || isLowerAscii(c) || (c >= 'A' && c <= 'Z'); }

bool validNick(const std::string& n) {
  if (n.empty() || n.size() > 20) return false;
  for (unsigned char c : n)
    if (!isAlnumAscii(c) && c != '_' && c != '-') return false;
  return true;
}

bool validRoom(const std::string& r) {
  if (r.size() < 2 || r.size() > 25 || r[0] != '#') return false;
  for (size_t i = 1; i < r.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(r[i]);
    if (!isLowerAscii(c) && !isDigit(c) && c != '_' && c != '-') return false;
  }
  return true;
}

std::string lower(std::string s) {
  for (auto& c : s)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return s;
}

std::string normalizeRoom(std::string r) {
  r = lower(r);
  if (r.empty() || r[0] != '#') r = "#" + r;
  return r;
}

uint32_t nextCodePoint(const std::string& s, size_t& i) {
  unsigned char c = static_cast<unsigned char>(s[i]);
  if (c < 0x80) {
    ++i;
    return c;
  }
  size_t len;
  uint32_t cp, min;
  if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; min = 0x80; }
  else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; min = 0x800; }
  else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; min = 0x10000; }
  else { ++i; return 0xFFFD; }
  if (i + len > s.size()) { ++i; return 0xFFFD; }
  for (size_t k = 1; k < len; ++k) {
    unsigned char cc = static_cast<unsigned char>(s[i + k]);
    if ((cc & 0xC0) != 0x80) { ++i; return 0xFFFD; }
    cp = cp << 6 | (cc & 0x3F);
  }
  if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) { ++i; return 0xFFFD; }
  i += len;
  return cp;
}

std::string sanitizeText(const std::string& s) {
  std::string o;
  o.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    size_t start = i;
    uint32_t cp = nextCodePoint(s, i);
    if (cp == '\t') { o += ' '; continue; }
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) continue;  // C0, DEL, C1
    if ((cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069)) continue;  // bidi
    if (cp == 0x2028 || cp == 0x2029) continue;            // line / paragraph separator
    if (cp == 0xFFFD) { o += "\xEF\xBF\xBD"; continue; }    // also repairs invalid bytes
    o.append(s, start, i - start);
  }
  return o;
}

std::string truncateUtf8(const std::string& s, size_t maxBytes) {
  if (s.size() <= maxBytes) return s;
  size_t n = maxBytes;
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
  return s.substr(0, n);
}

int codePointWidth(uint32_t cp) {
  if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
  // Combining marks, zero-width characters and variation selectors.
  if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x0483 && cp <= 0x0489) || (cp >= 0x0591 && cp <= 0x05BD) ||
      (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x200B && cp <= 0x200F) ||
      (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0xFE20 && cp <= 0xFE2F) ||
      cp == 0xFEFF || (cp >= 0xE0100 && cp <= 0xE01EF))
    return 0;
  // East Asian wide / fullwidth characters and emoji.
  if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x231A && cp <= 0x231B) || (cp >= 0x2329 && cp <= 0x232A) ||
      (cp >= 0x23E9 && cp <= 0x23EC) || cp == 0x23F0 || cp == 0x23F3 || (cp >= 0x25FD && cp <= 0x25FE) ||
      (cp >= 0x2614 && cp <= 0x2615) || (cp >= 0x2648 && cp <= 0x2653) || cp == 0x267F || cp == 0x2693 ||
      cp == 0x26A1 || (cp >= 0x26AA && cp <= 0x26AB) || (cp >= 0x26BD && cp <= 0x26BE) ||
      (cp >= 0x26C4 && cp <= 0x26C5) || cp == 0x26CE || cp == 0x26D4 || cp == 0x26EA ||
      (cp >= 0x26F2 && cp <= 0x26F3) || cp == 0x26F5 || cp == 0x26FA || cp == 0x26FD || cp == 0x2705 ||
      (cp >= 0x270A && cp <= 0x270B) || cp == 0x2728 || cp == 0x274C || cp == 0x274E ||
      (cp >= 0x2753 && cp <= 0x2755) || cp == 0x2757 || (cp >= 0x2795 && cp <= 0x2797) || cp == 0x27B0 ||
      cp == 0x27BF || (cp >= 0x2B1B && cp <= 0x2B1C) || cp == 0x2B50 || cp == 0x2B55 ||
      (cp >= 0x2E80 && cp <= 0x303E) || (cp >= 0x3041 && cp <= 0x33FF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
      (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xA000 && cp <= 0xA4CF) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
      (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
      (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1F64F) || (cp >= 0x1F680 && cp <= 0x1F6FF) ||
      (cp >= 0x1F900 && cp <= 0x1F9FF) || (cp >= 0x1FA70 && cp <= 0x1FAFF) || (cp >= 0x20000 && cp <= 0x3FFFD))
    return 2;
  return 1;
}

size_t displayWidth(const std::string& s) {
  size_t w = 0, i = 0;
  while (i < s.size()) w += static_cast<size_t>(codePointWidth(nextCodePoint(s, i)));
  return w;
}

static const char* kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64Encode(const std::string& in) {
  std::string out;
  out.reserve((in.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    uint32_t v = (uint8_t)in[i] << 16 | (uint8_t)in[i + 1] << 8 | (uint8_t)in[i + 2];
    out += kB64[v >> 18 & 63]; out += kB64[v >> 12 & 63];
    out += kB64[v >> 6 & 63];  out += kB64[v & 63];
  }
  size_t rest = in.size() - i;
  if (rest) {
    uint32_t v = (uint8_t)in[i] << 16 | (rest == 2 ? (uint8_t)in[i + 1] << 8 : 0);
    out += kB64[v >> 18 & 63]; out += kB64[v >> 12 & 63];
    out += rest == 2 ? kB64[v >> 6 & 63] : '=';
    out += '=';
  }
  return out;
}

bool base64Decode(const std::string& in, std::string& out) {
  if (in.size() % 4) return false;
  out.clear();
  out.reserve(in.size() / 4 * 3);
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  for (size_t i = 0; i < in.size(); i += 4) {
    int a = val(in[i]), b = val(in[i + 1]);
    bool last = i + 4 == in.size();
    int c = (last && in[i + 2] == '=') ? -2 : val(in[i + 2]);
    int d = (last && in[i + 3] == '=') ? -2 : val(in[i + 3]);
    if (a < 0 || b < 0 || c == -1 || d == -1 || (c == -2 && d != -2)) return false;
    uint32_t v = a << 18 | b << 12 | (c < 0 ? 0 : c) << 6 | (d < 0 ? 0 : d);
    out += char(v >> 16 & 255);
    if (c >= 0) out += char(v >> 8 & 255);
    if (d >= 0) out += char(v & 255);
  }
  return true;
}

void LineBuffer::append(const char* data, size_t len) {
  if (start_ > 0 && start_ >= buf_.size() / 2) {  // drop consumed bytes: amortised O(1)
    buf_.erase(0, start_);
    start_ = 0;
  }
  buf_.append(data, len);
}

bool LineBuffer::next(std::string& line) {
  size_t p = buf_.find('\n', start_ + scanned_);
  if (p == std::string::npos) {
    scanned_ = buf_.size() - start_;
    return false;
  }
  line.assign(buf_, start_, p - start_);
  start_ = p + 1;
  scanned_ = 0;
  if (start_ == buf_.size()) {
    buf_.clear();
    start_ = 0;
  }
  return true;
}

int64_t nowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
int64_t nowSec() { return static_cast<int64_t>(std::time(nullptr)); }

static std::string fmtTime(int64_t t, const char* f) {
  std::time_t tt = static_cast<std::time_t>(t);
  std::tm tm{};
  localtime_r(&tt, &tm);
  char b[64];
  std::strftime(b, sizeof b, f, &tm);
  return b;
}
std::string clockStr(int64_t t) { return fmtTime(t, "%H:%M"); }
std::string dateTimeStr(int64_t t) { return fmtTime(t, "%Y-%m-%d %H:%M:%S"); }

std::string humanSize(uint64_t b) {
  char buf[32];
  if (b < 1024) std::snprintf(buf, sizeof buf, "%llu B", (unsigned long long)b);
  else if (b < 1024 * 1024) std::snprintf(buf, sizeof buf, "%.1f KiB", b / 1024.0);
  else std::snprintf(buf, sizeof buf, "%.1f MiB", b / 1048576.0);
  return buf;
}

}  // namespace schat
