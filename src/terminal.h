// Terminal handling for the client: one-off prompts in normal (cooked) mode,
// and a raw-mode line editor so incoming messages never clobber what the user
// is typing. Falls back to plain line reading when stdin is not a TTY.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace schat {

int terminalColumns();  // 80 when unknown

// Prints `question` and reads one line from stdin, one byte at a time so no
// input is buffered away from later raw reads. echo=false hides the typing
// (passwords). Returns false on end of input.
bool promptLine(const std::string& question, std::string& answer, bool echo = true);

class LineEditor {
 public:
  using Completer = std::function<std::vector<std::string>(const std::string& word, bool firstWord)>;

  explicit LineEditor(bool interactive);  // enters raw mode when interactive
  ~LineEditor();
  LineEditor(const LineEditor&) = delete;
  LineEditor& operator=(const LineEditor&) = delete;

  bool interactive() const { return interactive_; }
  // plain: the prompt text; color: an SGR sequence such as "\033[1;36m", or "".
  void setPrompt(const std::string& plain, const std::string& color);
  void setCompleter(Completer c) { completer_ = std::move(c); }

  // Feed raw bytes read from stdin; completed lines are appended to `lines`.
  void feed(const char* data, size_t len, std::vector<std::string>& lines);
  // Print a message above the input line, then redraw the input line.
  void print(const std::string& text);
  void bell();
  void redraw();
  void clearScreen();
  // Call whenever the main loop wakes up: redraws after a resize or after
  // the program was suspended with Ctrl-Z and resumed with `fg`.
  void checkSignals();
  void finish();  // restore the terminal; idempotent

 private:
  void handleByte(unsigned char c, std::vector<std::string>& lines);
  void handleEscape(const std::string& seq);
  void complete();
  void insert(const std::string& s);
  void setBuffer(const std::string& s);
  size_t prevChar(size_t pos) const;
  size_t nextChar(size_t pos) const;
  size_t width(size_t from, size_t to) const;

  bool interactive_;
  std::string promptPlain_, promptColor_;
  std::string buf_;
  size_t cursor_ = 0;  // byte offset into buf_
  size_t view_ = 0;    // first byte shown when the line is wider than the terminal
  std::string esc_;    // partial escape sequence
  bool inEsc_ = false;
  std::string plainPending_;
  std::vector<std::string> history_;
  size_t histPos_ = 0;
  std::string histSaved_;
  Completer completer_;
};

}  // namespace schat
