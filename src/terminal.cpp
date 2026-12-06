#include "terminal.h"

#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>

#include "protocol.h"

namespace schat {
namespace {

termios g_saved;  // the terminal as we found it
termios g_want;   // the mode we keep while active: raw editor or hidden typing
volatile std::sig_atomic_t g_active = 0;  // 1 while g_want is in force
volatile std::sig_atomic_t g_resumed = 0, g_resized = 0;
bool g_handlers = false;

void writeAll(const char* s, size_t n) {
  while (n > 0) {
    ssize_t k = ::write(STDOUT_FILENO, s, n);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return;
    s += k;
    n -= static_cast<size_t>(k);
  }
}
void out(const std::string& s) { writeAll(s.data(), s.size()); }

void restoreAtExit() {
  if (g_active) {
    tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
    g_active = 0;
  }
}

void onFatal(int sig) {
  if (g_active) tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
  g_active = 0;
  std::signal(sig, SIG_DFL);
  std::raise(sig);
}

// Ctrl-Z: give the shell a normal terminal, stop, and take raw mode back on `fg`.
void onTstp(int) {
  int savedErrno = errno;
  bool active = g_active;
  if (active) {
    writeAll("\r\033[K", 4);
    tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
  }
  std::signal(SIGTSTP, SIG_DFL);
  sigset_t s;
  sigemptyset(&s);
  sigaddset(&s, SIGTSTP);
  sigprocmask(SIG_UNBLOCK, &s, nullptr);
  std::raise(SIGTSTP);  // stopped here until the shell continues us
  std::signal(SIGTSTP, onTstp);
  if (active) tcsetattr(STDIN_FILENO, TCSANOW, &g_want);
  g_resumed = 1;
  errno = savedErrno;
}

void onCont(int) {
  int savedErrno = errno;
  if (g_active) tcsetattr(STDIN_FILENO, TCSANOW, &g_want);
  g_resumed = 1;
  errno = savedErrno;
}

void onWinch(int) { g_resized = 1; }

void installHandlers() {
  if (g_handlers) return;
  g_handlers = true;
  std::atexit(restoreAtExit);
  for (int s : {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGSEGV, SIGABRT, SIGBUS}) std::signal(s, onFatal);
  std::signal(SIGTSTP, onTstp);
  std::signal(SIGCONT, onCont);
  std::signal(SIGWINCH, onWinch);
}

}  // namespace

int terminalColumns() {
  winsize ws{};
  if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
  return 80;
}

bool promptLine(const std::string& question, std::string& answer, bool echo) {
  out(question);
  bool hidden = false;
  if (!echo && isatty(STDIN_FILENO)) {
    installHandlers();
    if (tcgetattr(STDIN_FILENO, &g_saved) == 0) {
      g_want = g_saved;
      g_want.c_lflag &= ~static_cast<tcflag_t>(ECHO);
      g_want.c_lflag |= ECHONL;  // still move to the next line on Enter
      if (tcsetattr(STDIN_FILENO, TCSANOW, &g_want) == 0) {
        g_active = 1;
        hidden = true;
      }
    }
  }
  answer.clear();
  bool any = false;
  char ch;
  while (true) {
    ssize_t n = ::read(STDIN_FILENO, &ch, 1);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    any = true;
    if (ch == '\n') break;
    answer += ch;
  }
  if (!answer.empty() && answer.back() == '\r') answer.pop_back();
  if (hidden) {
    tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
    g_active = 0;
  }
  if (!any) out("\n");
  return any;
}

LineEditor::LineEditor(bool interactive) : interactive_(interactive) {
  if (!interactive_) return;
  installHandlers();
  if (tcgetattr(STDIN_FILENO, &g_saved) != 0) {
    interactive_ = false;
    return;
  }
  termios raw = g_saved;
  raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | IEXTEN);
  raw.c_iflag &= ~static_cast<tcflag_t>(IXON | ICRNL | INLCR | IGNCR);
  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;
  g_want = raw;
  if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
    interactive_ = false;
    return;
  }
  g_active = 1;
}

LineEditor::~LineEditor() { finish(); }

void LineEditor::finish() {
  if (interactive_ && g_active) {
    out("\r\033[K");
    tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
    g_active = 0;
  }
}

void LineEditor::setPrompt(const std::string& plain, const std::string& color) {
  promptPlain_ = plain;
  promptColor_ = color;
  redraw();
}

size_t LineEditor::prevChar(size_t pos) const {
  if (pos == 0) return 0;
  --pos;
  while (pos > 0 && (static_cast<unsigned char>(buf_[pos]) & 0xC0) == 0x80) --pos;
  return pos;
}

size_t LineEditor::nextChar(size_t pos) const {
  if (pos >= buf_.size()) return buf_.size();
  ++pos;
  while (pos < buf_.size() && (static_cast<unsigned char>(buf_[pos]) & 0xC0) == 0x80) ++pos;
  return pos;
}

size_t LineEditor::width(size_t from, size_t to) const { return displayWidth(buf_.substr(from, to - from)); }

// Draws the prompt and the part of the input around the cursor that fits on
// one terminal row. Longer input scrolls sideways (a "<" marks hidden text on
// the left), so the line never wraps and "\r\033[K" always erases all of it.
void LineEditor::redraw() {
  if (!interactive_ || !g_active) return;
  int cols = terminalColumns();
  int promptW = static_cast<int>(displayWidth(promptPlain_));
  bool showPrompt = cols - 1 - promptW >= 8;
  int avail = cols - 1 - (showPrompt ? promptW : 0);  // the last column stays empty
  if (avail < 2) avail = 2;
  if (view_ > buf_.size()) view_ = 0;
  if (cursor_ < view_) {  // moved left past the window: re-centre a little
    view_ = cursor_;
    while (view_ > 0 && static_cast<int>(width(prevChar(view_), cursor_)) <= avail / 3) view_ = prevChar(view_);
  }
  int marker = view_ > 0 ? 1 : 0;
  int w = static_cast<int>(width(view_, cursor_));
  while (w > avail - 1 - marker && view_ < cursor_) {  // keep one column for the cursor
    size_t n = nextChar(view_);
    w -= static_cast<int>(width(view_, n));
    view_ = n;
    marker = 1;
  }
  size_t end = cursor_;
  int used = marker + w;
  while (end < buf_.size()) {
    size_t n = nextChar(end);
    int cw = static_cast<int>(width(end, n));
    if (used + cw > avail) break;
    used += cw;
    end = n;
  }
  std::string s = "\r\033[K";
  if (showPrompt) s += promptColor_.empty() ? promptPlain_ : promptColor_ + promptPlain_ + "\033[0m";
  if (marker) s += "<";
  s.append(buf_, view_, end - view_);
  int back = static_cast<int>(width(cursor_, end));
  if (back > 0) s += "\033[" + std::to_string(back) + "D";
  out(s);
}

void LineEditor::print(const std::string& text) {
  if (!interactive_ || !g_active) {
    out(text + "\n");
    return;
  }
  std::string t;
  t.reserve(text.size() + 8);
  for (char c : text) {
    if (c == '\n') t += "\r\n";
    else t += c;
  }
  out("\r\033[K" + t + "\r\n");
  redraw();
}

void LineEditor::bell() {
  if (interactive_) out("\a");
}

void LineEditor::clearScreen() {
  if (interactive_) out("\033[2J\033[H");
  redraw();
}

void LineEditor::checkSignals() {
  if (!interactive_) return;
  if (g_resumed || g_resized) {
    g_resumed = 0;
    g_resized = 0;
    redraw();
  }
}

void LineEditor::insert(const std::string& s) {
  buf_.insert(cursor_, s);
  cursor_ += s.size();
}

void LineEditor::setBuffer(const std::string& s) {
  buf_ = s;
  cursor_ = buf_.size();
  view_ = 0;
}

void LineEditor::feed(const char* data, size_t len, std::vector<std::string>& lines) {
  if (!interactive_) {
    plainPending_.append(data, len);
    size_t p;
    while ((p = plainPending_.find('\n')) != std::string::npos) {
      std::string l = plainPending_.substr(0, p);
      if (!l.empty() && l.back() == '\r') l.pop_back();
      lines.push_back(l);
      plainPending_.erase(0, p + 1);
    }
    return;
  }
  for (size_t i = 0; i < len; ++i) handleByte(static_cast<unsigned char>(data[i]), lines);
  redraw();
}

void LineEditor::handleByte(unsigned char c, std::vector<std::string>& lines) {
  if (inEsc_) {
    esc_ += static_cast<char>(c);
    // Sequences look like ESC [ ... final  or  ESC O x
    if (esc_.size() == 1 && c != '[' && c != 'O') {
      inEsc_ = false;
      esc_.clear();
      return;
    }
    if (esc_.size() >= 2 && c >= 0x40 && c <= 0x7E) {
      handleEscape(esc_);
      inEsc_ = false;
      esc_.clear();
    } else if (esc_.size() > 8) {
      inEsc_ = false;
      esc_.clear();
    }
    return;
  }
  switch (c) {
    case 27: inEsc_ = true; esc_.clear(); return;
    case '\r':
    case '\n': {
      std::string line = buf_;
      out("\r\033[K");
      if (!line.empty() && (history_.empty() || history_.back() != line)) history_.push_back(line);
      if (history_.size() > 500) history_.erase(history_.begin());
      histPos_ = history_.size();
      setBuffer("");
      lines.push_back(line);
      return;
    }
    case 127:
    case 8: {  // backspace
      size_t p = prevChar(cursor_);
      buf_.erase(p, cursor_ - p);
      cursor_ = p;
      return;
    }
    case 1: cursor_ = 0; return;                  // Ctrl-A
    case 5: cursor_ = buf_.size(); return;        // Ctrl-E
    case 2: cursor_ = prevChar(cursor_); return;  // Ctrl-B
    case 6: cursor_ = nextChar(cursor_); return;  // Ctrl-F
    case 4:                                       // Ctrl-D: delete, or quit on an empty line
      if (buf_.empty()) { lines.push_back("/quit"); return; }
      buf_.erase(cursor_, nextChar(cursor_) - cursor_);
      return;
    case 11: buf_.erase(cursor_); return;         // Ctrl-K
    case 12: out("\033[2J\033[H"); return;        // Ctrl-L
    case 21: buf_.erase(0, cursor_); cursor_ = 0; return;  // Ctrl-U
    case 23: {                                    // Ctrl-W: delete the previous word
      size_t p = cursor_;
      while (p > 0 && buf_[p - 1] == ' ') --p;
      while (p > 0 && buf_[p - 1] != ' ') --p;
      buf_.erase(p, cursor_ - p);
      cursor_ = p;
      return;
    }
    case '\t': complete(); return;
    default:
      if (c >= 32) insert(std::string(1, static_cast<char>(c)));
  }
}

void LineEditor::handleEscape(const std::string& seq) {
  char f = seq.back();
  if (f == 'A' || f == 'B') {  // history up / down
    if (history_.empty()) return;
    if (histPos_ == history_.size()) histSaved_ = buf_;
    if (f == 'A' && histPos_ > 0) --histPos_;
    else if (f == 'B' && histPos_ < history_.size()) ++histPos_;
    setBuffer(histPos_ == history_.size() ? histSaved_ : history_[histPos_]);
  } else if (f == 'C') {
    cursor_ = nextChar(cursor_);
  } else if (f == 'D') {
    cursor_ = prevChar(cursor_);
  } else if (f == 'H' || seq == "[1~" || seq == "[7~") {
    cursor_ = 0;
  } else if (f == 'F' || seq == "[4~" || seq == "[8~") {
    cursor_ = buf_.size();
  } else if (seq == "[3~") {
    buf_.erase(cursor_, nextChar(cursor_) - cursor_);
  }
}

void LineEditor::complete() {
  if (!completer_) return;
  size_t start = cursor_;
  while (start > 0 && buf_[start - 1] != ' ') --start;
  std::string word = buf_.substr(start, cursor_ - start);
  bool first = buf_.find_first_not_of(' ') >= start;
  auto cands = completer_(word, first);
  if (cands.empty()) {
    bell();
    return;
  }
  if (cands.size() == 1) {
    std::string c = cands[0];
    bool atLineStartNick = first && start == 0 && !c.empty() && c[0] != '/' && c[0] != '#';
    c += atLineStartNick ? ": " : " ";
    buf_.replace(start, cursor_ - start, c);
    cursor_ = start + c.size();
    return;
  }
  // Extend to the longest common prefix, then list the candidates.
  std::string pre = cands[0];
  for (auto& c : cands) {
    size_t i = 0;
    while (i < pre.size() && i < c.size() && pre[i] == c[i]) ++i;
    pre.resize(i);
  }
  if (pre.size() > word.size()) {
    buf_.replace(start, cursor_ - start, pre);
    cursor_ = start + pre.size();
  } else {
    std::string list;
    for (auto& c : cands) list += c + "  ";
    print(list);
  }
}

}  // namespace schat
