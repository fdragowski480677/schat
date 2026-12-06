#include "client.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "discovery.h"
#include "net.h"
#include "protocol.h"
#include "terminal.h"

namespace schat {
namespace {

// Outgoing chat lines are paced just under the server's flood limit
// (12 at once, then 3 per second), so pasted or piped text is never dropped.
constexpr double kBurst = 10, kRefillPerSec = 2.5;
constexpr int kConnectTimeoutMs = 8000;
constexpr int kLoginTimeoutMs = 10000;

struct PendingFile {
  int id;
  std::string from, name, data;
};

const std::vector<std::string> kCommands = {
    "/help", "/join", "/part", "/switch", "/rooms", "/who", "/users", "/whois", "/nick", "/msg",
    "/r", "/me", "/topic", "/away", "/back", "/send", "/accept", "/reject", "/files", "/ignore",
    "/unignore", "/clear", "/quit"};

std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
  return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// Splits "word rest of line" at the first run of spaces.
std::string firstWord(const std::string& s, std::string& rest) {
  size_t p = s.find(' ');
  if (p == std::string::npos) {
    rest.clear();
    return s;
  }
  size_t q = s.find_first_not_of(' ', p);
  rest = q == std::string::npos ? "" : s.substr(q);
  return s.substr(0, p);
}

// Does this input line send a command that counts against the flood limit?
bool needsToken(const std::string& raw) {
  std::string line = trim(raw);
  if (line.empty()) return false;
  if (line[0] != '/' || line.rfind("//", 0) == 0) return true;
  std::string rest, cmd = lower(firstWord(line, rest));
  static const std::set<std::string> chatty = {"/me", "/msg", "/m", "/query", "/r", "/reply", "/send",
                                               "/nick", "/topic", "/join", "/j"};
  return chatty.count(cmd) > 0;
}

bool isNickChar(unsigned char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
}

std::string safeFileName(std::string n) {
  n = sanitizeText(n);
  n = n.substr(n.find_last_of("/\\") + 1);
  for (auto& ch : n)
    if (ch == ':') ch = '_';
  if (n.empty() || n == "." || n == "..") n = "file";
  if (n[0] == '.') n = "_" + n;
  return truncateUtf8(n, kMaxFileName);
}

class Client {
 public:
  explicit Client(ClientOptions o) : opt_(std::move(o)) {}
  int run();

 private:
  // presentation
  std::string c(const char* code) const { return opt_.color ? std::string("\033[") + code + "m" : ""; }
  std::string reset() const { return c("0"); }
  std::string ts(int64_t t) const { return opt_.timestamps ? c("2") + clockStr(t) + reset() + " " : ""; }
  std::string nickColor(const std::string& n) const;
  std::string roomTag(const std::string& room) const;
  void show(const std::string& s);
  void sys(const std::string& s) { show(c("33") + "-- " + s + reset()); }
  void error(const std::string& s) { show(c("1;31") + "!! " + s + reset()); }
  void bell() {
    if (opt_.bell && ed_) ed_->bell();
  }
  void updatePrompt();

  // startup
  bool findServer(bool tty);
  bool chooseNick(bool tty);
  bool connectAndLogin(bool tty, LineBuffer& inbuf, std::vector<std::string>& welcome);
  bool readReply(LineBuffer& inbuf, std::vector<std::string>& reply);

  void send(const std::vector<std::string>& f);
  void handleServer(std::vector<std::string> f);
  void handleInput(const std::string& line);
  void processInput();
  void refill();
  int msUntilToken() const;
  void sendFile(const std::string& nick, std::string path);
  void acceptFile(int id);
  bool mentionsMe(const std::string& text) const;
  bool sharesRoomWith(const std::string& nick) const;
  bool inRoom(const std::string& room) const;
  std::vector<std::string> complete(const std::string& word, bool first);
  void printHelp();

  ClientOptions opt_;
  std::unique_ptr<LineEditor> ed_;
  int fd_ = -1;
  bool running_ = true;
  int exitCode_ = 0;
  bool needPassword_ = false;
  std::string nick_, serverName_, current_;
  std::vector<std::string> joined_;  // in join order
  std::map<std::string, std::set<std::string>> members_;  // joined rooms only
  std::set<std::string> ignored_;  // lowercase nicks
  std::string lastPrivFrom_;
  bool partnerGone_ = false;
  std::vector<PendingFile> files_;
  size_t pendingBytes_ = 0;
  int nextFileId_ = 1;
  bool inHistory_ = false;
  // Typed or piped lines wait here until we are in a room and the flood limit allows.
  std::deque<std::string> input_;
  bool joinedOnce_ = false;
  bool queueNoticeShown_ = false;
  double tokens_ = kBurst;
  int64_t lastRefill_ = 0;
  std::string byeToken_;
  bool byeAcked_ = false;
};

std::string Client::nickColor(const std::string& n) const {
  static const char* palette[] = {"31", "32", "34", "35", "36", "91", "92", "94", "95", "96"};
  unsigned h = 5381;
  for (char ch : lower(n)) h = h * 33 + static_cast<unsigned char>(ch);
  return c("1") + c(palette[h % 10]) + n + reset();
}

std::string Client::roomTag(const std::string& room) const {
  if (joined_.size() <= 1 && room == current_) return "";
  return (room == current_ ? c("1;37") : c("2")) + room + reset() + " ";
}

void Client::show(const std::string& s) {
  if (ed_) {
    ed_->print(s);
  } else {
    std::fputs((s + "\n").c_str(), stdout);
    std::fflush(stdout);
  }
}

void Client::updatePrompt() {
  if (ed_) ed_->setPrompt(current_ + "> ", opt_.color ? "\033[1;36m" : "");
}

bool Client::inRoom(const std::string& room) const {
  return std::find(joined_.begin(), joined_.end(), room) != joined_.end();
}

bool Client::sharesRoomWith(const std::string& nick) const {
  for (auto& [room, m] : members_)
    if (m.count(nick)) return true;
  return false;
}

void Client::send(const std::vector<std::string>& f) {
  if (fd_ >= 0 && !sendAll(fd_, encode(f))) {
    error("Connection lost while sending");
    running_ = false;
    exitCode_ = 1;
  }
}

bool Client::mentionsMe(const std::string& text) const {
  if (nick_.empty()) return false;
  std::string t = lower(text), n = lower(nick_);
  for (size_t p = t.find(n); p != std::string::npos; p = t.find(n, p + 1)) {
    bool l = p == 0 || !isNickChar(static_cast<unsigned char>(t[p - 1]));
    size_t e = p + n.size();
    bool r = e >= t.size() || !isNickChar(static_cast<unsigned char>(t[e]));
    if (l && r) return true;
  }
  return false;
}

void Client::refill() {
  int64_t now = nowMs();
  tokens_ = std::min(kBurst, tokens_ + static_cast<double>(now - lastRefill_) / 1000.0 * kRefillPerSec);
  lastRefill_ = now;
}

int Client::msUntilToken() const {
  if (tokens_ >= 1) return 0;
  return static_cast<int>((1 - tokens_) / kRefillPerSec * 1000) + 5;
}

void Client::handleServer(std::vector<std::string> f) {
  if (f.empty()) return;
  const std::string cmd = f[0];
  // Everything from the network is untrusted: strip terminal control codes.
  for (size_t i = 1; i < f.size(); ++i)
    if (!(cmd == "FILE" && i == 5)) f[i] = sanitizeText(f[i]);
  auto a = [&](size_t i) -> const std::string& {
    static const std::string empty;
    return i < f.size() ? f[i] : empty;
  };
  auto t = [&](size_t i) -> int64_t { return std::atoll(a(i).c_str()); };
  auto ignored = [&](const std::string& n) { return ignored_.count(lower(n)) > 0; };

  if (cmd == "WELCOME") {
    nick_ = a(1);
    serverName_ = a(2);
    show(c("1;32") + "Connected to \"" + serverName_ + "\" (server v" + a(4) + ") as " + nick_ + reset());
    if (!a(3).empty()) show(c("1") + a(3) + reset());
    refill();
    tokens_ -= 1;
    send({"JOIN", opt_.room});
  } else if (cmd == "MSG" || cmd == "ME") {
    if (ignored(a(3))) return;
    const std::string &room = a(1), &text = a(4);
    bool hl = !inHistory_ && a(3) != nick_ && mentionsMe(text);
    std::string body = cmd == "MSG" ? nickColor(a(3)) + ": " + (hl ? c("1;43;30") + text + reset() : text)
                                    : c("35") + "* " + reset() + nickColor(a(3)) + " " + text;
    std::string line = ts(t(2)) + roomTag(room) + body;
    if (inHistory_) line = c("2") + "~ " + reset() + line;
    show(line);
    if (hl) bell();
  } else if (cmd == "PRIV") {
    const std::string &from = a(2), &to = a(3);
    if (from != nick_ && ignored(from)) return;
    if (from == nick_) {
      show(ts(t(1)) + c("1;35") + "[you -> " + to + "] " + reset() + a(4));
    } else {
      lastPrivFrom_ = from;
      partnerGone_ = false;
      show(ts(t(1)) + c("1;35") + "[" + from + " -> you] " + reset() + a(4));
      bell();
    }
  } else if (cmd == "JOINED") {
    const std::string &room = a(1), &who = a(3);
    if (who == nick_) {
      if (!inRoom(room)) joined_.push_back(room);
      members_[room].insert(who);
      current_ = room;
      joinedOnce_ = true;
      updatePrompt();
      sys("You joined " + room);
    } else {
      if (inRoom(room)) members_[room].insert(who);
      if (!ignored(who)) sys(ts(t(2)) + roomTag(room) + who + " joined");
    }
  } else if (cmd == "PARTED") {
    const std::string &room = a(1), &who = a(3);
    if (members_.count(room)) members_[room].erase(who);
    if (who != nick_ && !ignored(who)) sys(ts(t(2)) + roomTag(room) + who + " left (" + a(4) + ")");
  } else if (cmd == "PARTOK") {
    const std::string& room = a(1);
    joined_.erase(std::remove(joined_.begin(), joined_.end(), room), joined_.end());
    members_.erase(room);
    sys("You left " + room);
    if (current_ == room) current_ = joined_.empty() ? "" : joined_.back();
    updatePrompt();
  } else if (cmd == "SWITCH") {
    current_ = a(1);
    updatePrompt();
    sys("Now talking in " + current_);
  } else if (cmd == "QUIT") {  // sent to everyone, so stale nicks are forgotten everywhere
    const std::string& who = a(2);
    bool shared = sharesRoomWith(who);
    for (auto& [r, m] : members_) m.erase(who);
    if (who == lastPrivFrom_) partnerGone_ = true;
    if (shared && !ignored(who)) sys(ts(t(1)) + who + " disconnected (" + a(3) + ")");
  } else if (cmd == "NICK") {  // sent to everyone
    const std::string &from = a(1), &to = a(2);
    bool known = sharesRoomWith(from) || from == lastPrivFrom_;
    for (auto& [r, m] : members_)
      if (m.erase(from)) m.insert(to);
    if (from == lastPrivFrom_) lastPrivFrom_ = to;  // /r follows the person, not the old name
    bool wasIgnored = ignored_.erase(lower(from)) > 0;
    if (wasIgnored) ignored_.insert(lower(to));      // so does /ignore
    if (from == nick_) {
      nick_ = to;
      sys("You are now known as " + nick_);
    } else if (known && !wasIgnored) {
      sys(from + " is now known as " + to);
    }
  } else if (cmd == "WHO") {
    const std::string& room = a(1);
    std::string list;
    std::set<std::string> m;
    for (size_t i = 2; i < f.size(); ++i) {
      std::string n = f[i].substr(0, f[i].find(' '));
      m.insert(n);
      list += (i > 2 ? ", " : "") + nickColor(n) + (f[i].size() > n.size() ? c("2") + " (away)" + reset() : "");
    }
    if (inRoom(room)) members_[room] = m;
    sys("In " + room + " (" + std::to_string(f.size() - 2) + "): " + reset() + list);
  } else if (cmd == "USERS") {
    std::string list;
    for (size_t i = 1; i < f.size(); ++i) list += (i > 1 ? ", " : "") + f[i];
    sys("Online (" + std::to_string(f.size() - 1) + "): " + list);
  } else if (cmd == "ROOMS") {
    sys("Rooms on " + serverName_ + ":");
    for (size_t i = 1; i < f.size(); ++i) {
      std::istringstream ss(f[i]);
      std::string name, count, topic;
      ss >> name >> count;
      std::getline(ss, topic);
      show("   " + c("1") + name + reset() + "  " + count + " user(s)" + (topic.size() > 1 ? "  -" + topic : ""));
    }
  } else if (cmd == "WHOIS") {
    sys(a(1) + " @ " + a(2) + ", online since " + dateTimeStr(t(3)) + ", in: " + a(4) +
        (a(5).empty() ? "" : ", away: " + a(5)));
  } else if (cmd == "TOPIC") {
    sys(roomTag(a(1)) + "Topic of " + a(1) + (a(2).empty() ? "" : " (set by " + a(2) + ")") + ": " + c("1") +
        a(3) + reset());
  } else if (cmd == "HISTORY_BEGIN") {
    inHistory_ = true;
    sys("Last " + a(2) + " message(s) in " + a(1) + ":");
  } else if (cmd == "HISTORY_END") {
    inHistory_ = false;
    sys("End of history");
  } else if (cmd == "ANNOUNCE") {
    show(ts(t(1)) + c("1;41;37") + " SERVER " + reset() + " " + c("1") + a(2) + reset());
    bell();
  } else if (cmd == "FILE") {  // FILE ts from name size base64
    const std::string &from = a(2), name = safeFileName(a(3));
    if (ignored(from) || f.size() < 6) return;
    std::string data;
    if (!base64Decode(f[5], data)) {
      error("Received a corrupt file from " + from);
      return;
    }
    if (files_.size() >= kMaxPendingFiles || pendingBytes_ + data.size() > kMaxPendingBytes) {
      sys("Ignored \"" + name + "\" from " + from + ": too many files are waiting (/accept or /reject them first)");
      return;
    }
    PendingFile pf{nextFileId_++, from, name, std::move(data)};
    pendingBytes_ += pf.data.size();
    sys(ts(t(1)) + from + " wants to send you \"" + pf.name + "\" (" + humanSize(pf.data.size()) +
        ").  /accept " + std::to_string(pf.id) + "  or  /reject " + std::to_string(pf.id));
    files_.push_back(std::move(pf));
    bell();
  } else if (cmd == "INFO") {
    sys(a(1));
  } else if (cmd == "ERR") {
    error(a(2));
    joinedOnce_ = true;  // e.g. the first room was refused: do not hold typed lines forever
    if (a(1) == "KICKED" || a(1) == "SHUTDOWN") {
      running_ = false;
      exitCode_ = 1;
    }
  } else if (cmd == "PONG") {
    if (!byeToken_.empty() && a(1) == byeToken_) byeAcked_ = true;
  }
}

void Client::sendFile(const std::string& nick, std::string path) {
  if (path.size() > 1 && path[0] == '~' && path[1] == '/' && std::getenv("HOME"))
    path = std::string(std::getenv("HOME")) + path.substr(1);
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) {
    error("Cannot open " + path + ": " + std::strerror(errno));
    return;
  }
  if (S_ISDIR(st.st_mode)) {
    error(path + " is a folder - send files one at a time (or zip the folder first)");
    return;
  }
  if (!S_ISREG(st.st_mode)) {
    error(path + " is not a regular file");
    return;
  }
  if (static_cast<uint64_t>(st.st_size) > kMaxFile) {
    error("File too large: " + humanSize(static_cast<uint64_t>(st.st_size)) + " (max " + humanSize(kMaxFile) + ")");
    return;
  }
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    error("Cannot open " + path + ": " + std::strerror(errno));
    return;
  }
  std::string data(static_cast<size_t>(st.st_size), '\0');
  size_t got = 0;
  while (got < data.size()) {
    ssize_t n = ::read(fd, &data[got], data.size() - got);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    got += static_cast<size_t>(n);
  }
  ::close(fd);
  if (got != data.size()) {
    error("Could not read all of " + path);
    return;
  }
  std::string name = safeFileName(path);
  send({"FILE", nick, name, std::to_string(data.size()), base64Encode(data)});
}

void Client::acceptFile(int id) {
  auto it = std::find_if(files_.begin(), files_.end(), [&](const PendingFile& f) { return f.id == id || id == 0; });
  if (it == files_.end()) {
    error(id ? "No pending file #" + std::to_string(id) : "No files waiting");
    return;
  }
  ::mkdir(opt_.downloadDir.c_str(), 0755);
  const std::string& base = it->name;
  size_t dot = base.find_last_of('.');
  std::string stem = dot == std::string::npos || dot == 0 ? base : base.substr(0, dot);
  std::string ext = dot == std::string::npos || dot == 0 ? "" : base.substr(dot);
  for (int i = 0; i < 1000; ++i) {
    std::string path = opt_.downloadDir + "/" + (i == 0 ? base : stem + " (" + std::to_string(i) + ")" + ext);
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);  // never overwrite anything
    if (fd < 0) {
      if (errno == EEXIST) continue;
      error("Could not save " + path + ": " + std::strerror(errno));
      return;
    }
    size_t off = 0;
    while (off < it->data.size()) {
      ssize_t n = ::write(fd, it->data.data() + off, it->data.size() - off);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
    ::close(fd);
    if (off != it->data.size()) {
      error("Could not write all of " + path);
      return;
    }
    sys("Saved " + path + " (" + humanSize(it->data.size()) + ") from " + it->from);
    pendingBytes_ -= it->data.size();
    files_.erase(it);
    return;
  }
  error("Could not find a free file name in " + opt_.downloadDir);
}

void Client::printHelp() {
  auto row = [&](const std::string& cmd, const std::string& d) {
    std::string pad = cmd.size() < 28 ? std::string(28 - cmd.size(), ' ') : " ";
    show("  " + c("1") + cmd + reset() + pad + d);
  };
  show(c("1;36") + "Chatting" + reset());
  row("<text>", "message the current room");
  row("/me <action>", "emote, e.g. /me waves");
  row("/msg <nick> <text>", "private message");
  row("/r <text>", "reply to the last private message");
  show(c("1;36") + "Rooms" + reset());
  row("/join <#room>", "join (or create) a room and switch to it");
  row("/switch [#room]", "talk in another joined room (also /sw)");
  row("/part [#room] [reason]", "leave a room (default: current)");
  row("/rooms", "list all rooms on the server");
  row("/who [#room]", "who is in a room");
  row("/topic [text]", "show or set the current room's topic");
  show(c("1;36") + "People" + reset());
  row("/users", "everyone online");
  row("/whois <nick>", "details about a user");
  row("/nick <name>", "change your nickname");
  row("/away [reason] | /back", "mark yourself away / back");
  row("/ignore <nick> | /unignore", "hide (or unhide) someone's messages");
  show(c("1;36") + "Files" + reset());
  row("/send <nick> <path>", "send a file (max " + humanSize(kMaxFile) + ")");
  row("/files", "list files offered to you");
  row("/accept [id] | /reject <id>", "save or discard an offered file");
  show(c("1;36") + "Other" + reset());
  row("/clear", "clear the screen (or Ctrl-L)");
  row("/quit [reason]", "leave (or Ctrl-D on an empty line)");
  show(c("2") + "Keys: Tab completes nicks/rooms/commands, Up/Down history, Ctrl-A/E/U/K/W edit, Ctrl-Z suspends. "
                "Start a line with // to send a literal '/'." + reset());
}

void Client::handleInput(const std::string& raw) {
  std::string line = raw;
  while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
  if (line.find_first_not_of(" \t") == std::string::npos) return;
  if (line[0] != '/' || line.rfind("//", 0) == 0) {
    if (current_.empty()) {
      error("You are not in a room - /join #lobby");
      return;
    }
    std::string text = line[0] == '/' ? line.substr(1) : line;
    if (text.size() > kMaxText) {
      error("Message too long (" + std::to_string(text.size()) + " bytes, max " + std::to_string(kMaxText) + ")");
      return;
    }
    send({"MSG", current_, text});
    return;
  }
  std::string rest, tail, cmd = lower(firstWord(line, rest));

  if (cmd == "/help" || cmd == "/?") {
    printHelp();
  } else if (cmd == "/quit" || cmd == "/exit" || cmd == "/q") {
    send({"QUIT", rest});
    running_ = false;
  } else if (cmd == "/join" || cmd == "/j") {
    if (rest.empty()) { error("Usage: /join #room"); return; }
    std::string r = normalizeRoom(firstWord(rest, tail));
    if (!validRoom(r)) { error("Room names look like #name: a-z, 0-9, _ and -, up to 24 characters"); return; }
    send({"JOIN", r});
  } else if (cmd == "/switch" || cmd == "/sw") {
    if (rest.empty()) {  // cycle through joined rooms
      if (joined_.empty()) return;
      auto it = std::find(joined_.begin(), joined_.end(), current_);
      current_ = (it == joined_.end() || ++it == joined_.end()) ? joined_.front() : *it;
    } else {
      std::string r = normalizeRoom(firstWord(rest, tail));
      if (!inRoom(r)) { error("You are not in " + r + " - use /join " + r); return; }
      current_ = r;
    }
    updatePrompt();
    sys("Now talking in " + current_);
  } else if (cmd == "/part" || cmd == "/leave") {
    std::string r = current_;
    if (!rest.empty() && rest[0] == '#') r = normalizeRoom(firstWord(rest, tail));
    else tail = rest;
    if (r.empty()) { error("You are not in a room"); return; }
    if (!inRoom(r)) { error("You are not in " + r); return; }
    send({"PART", r, tail});
  } else if (cmd == "/rooms" || cmd == "/list") {
    send({"ROOMS"});
  } else if (cmd == "/who" || cmd == "/names") {
    std::string r = rest.empty() ? current_ : normalizeRoom(firstWord(rest, tail));
    if (r.empty()) { error("Usage: /who #room"); return; }
    send({"WHO", r});
  } else if (cmd == "/users") {
    send({"USERS"});
  } else if (cmd == "/whois") {
    if (rest.empty()) { error("Usage: /whois <nick>"); return; }
    send({"WHOIS", firstWord(rest, tail)});
  } else if (cmd == "/nick") {
    if (rest.empty()) { sys("You are " + nick_); return; }
    if (!validNick(rest)) {
      error("Nicknames are 1-20 characters: letters A-Z, digits, _ and - (no spaces or accents)");
      return;
    }
    send({"NICK", rest});
  } else if (cmd == "/msg" || cmd == "/m" || cmd == "/query") {
    std::string who = firstWord(rest, tail);
    if (who.empty() || tail.empty()) { error("Usage: /msg <nick> <text>"); return; }
    if (tail.size() > kMaxText) { error("Message too long (max " + std::to_string(kMaxText) + " bytes)"); return; }
    send({"PRIV", who, tail});
  } else if (cmd == "/r" || cmd == "/reply") {
    if (lastPrivFrom_.empty()) { error("Nobody has messaged you yet"); return; }
    if (partnerGone_) { error(lastPrivFrom_ + " has left the chat"); return; }
    if (rest.size() > kMaxText) { error("Message too long (max " + std::to_string(kMaxText) + " bytes)"); return; }
    if (!rest.empty()) send({"PRIV", lastPrivFrom_, rest});
  } else if (cmd == "/me") {
    if (current_.empty()) { error("You are not in a room - /join #lobby"); return; }
    if (rest.empty()) return;
    send({"ME", current_, rest});
  } else if (cmd == "/topic") {
    if (current_.empty()) { error("You are not in a room - /join #lobby"); return; }
    if (rest.empty()) send({"TOPIC", current_});
    else send({"TOPIC", current_, rest});
  } else if (cmd == "/away") {
    send({"AWAY", rest.empty() ? "away" : rest});
  } else if (cmd == "/back") {
    send({"AWAY", ""});
  } else if (cmd == "/ignore") {
    if (rest.empty()) {
      std::string l;
      for (auto& n : ignored_) l += n + " ";
      sys(ignored_.empty() ? "You are not ignoring anyone" : "Ignoring: " + l);
    } else {
      ignored_.insert(lower(rest));
      sys("Ignoring " + rest);
    }
  } else if (cmd == "/unignore") {
    ignored_.erase(lower(rest));
    sys("No longer ignoring " + rest);
  } else if (cmd == "/send") {
    std::string who = firstWord(rest, tail);
    if (who.empty() || tail.empty()) { error("Usage: /send <nick> <path>"); return; }
    sendFile(who, tail);
  } else if (cmd == "/files") {
    if (files_.empty()) sys("No files waiting");
    for (auto& f : files_)
      sys("#" + std::to_string(f.id) + "  " + f.name + "  " + humanSize(f.data.size()) + "  from " + f.from);
  } else if (cmd == "/accept") {
    acceptFile(rest.empty() ? 0 : std::atoi(rest.c_str()));
  } else if (cmd == "/reject") {
    int id = std::atoi(rest.c_str());
    auto it = std::find_if(files_.begin(), files_.end(), [&](const PendingFile& f) { return f.id == id; });
    if (it == files_.end()) { error("No pending file #" + rest); return; }
    pendingBytes_ -= it->data.size();
    files_.erase(it);
    sys("Rejected file #" + rest);
  } else if (cmd == "/clear" || cmd == "/cls") {
    if (ed_) ed_->clearScreen();
  } else {
    error("Unknown command " + cmd + " - try /help");
  }
}

void Client::processInput() {
  while (running_ && joinedOnce_ && !input_.empty()) {
    if (needsToken(input_.front())) {
      refill();
      if (tokens_ < 1) {
        if (!queueNoticeShown_ && input_.size() > 3 && ed_ && ed_->interactive()) {
          sys(std::to_string(input_.size()) + " lines queued - sending about 3 per second (the server's flood limit)");
          queueNoticeShown_ = true;
        }
        return;
      }
      tokens_ -= 1;
    }
    std::string line = input_.front();
    input_.pop_front();
    handleInput(line);
  }
  if (input_.empty()) queueNoticeShown_ = false;
}

std::vector<std::string> Client::complete(const std::string& word, bool first) {
  std::vector<std::string> out;
  std::set<std::string> pool;
  if (!word.empty() && word[0] == '/' && first) {
    pool.insert(kCommands.begin(), kCommands.end());
  } else if (!word.empty() && word[0] == '#') {
    for (auto& r : joined_) pool.insert(r);
  } else {
    for (auto& [r, m] : members_) pool.insert(m.begin(), m.end());
    pool.erase(nick_);
  }
  std::string lw = lower(word);
  for (auto& p : pool)
    if (lower(p).rfind(lw, 0) == 0) out.push_back(p);
  return out;
}

bool Client::findServer(bool tty) {
  std::printf("Searching the LAN for schat servers...\n");
  std::fflush(stdout);
  auto servers = discoverServers(opt_.discoveryPort, 1200);
  if (servers.empty()) {
    std::printf("No servers found. Start one with `schat server`, or connect directly:\n"
                "  schat client <ip>[:port]\n");
    return false;
  }
  size_t pick = 0;
  if (servers.size() > 1) {
    printServers(servers, opt_.color);
    if (!tty) {
      std::fprintf(stderr, "Several servers found - choose one with: schat client <address>\n");
      return false;
    }
    while (true) {
      std::string l;
      if (!promptLine("Connect to which server [1-" + std::to_string(servers.size()) + "]? ", l)) return false;
      long v = std::strtol(trim(l).c_str(), nullptr, 10);
      if (v >= 1 && v <= static_cast<long>(servers.size())) {
        pick = static_cast<size_t>(v - 1);
        break;
      }
      std::printf("Please type a number from 1 to %zu.\n", servers.size());
    }
  }
  opt_.host = servers[pick].host;
  opt_.port = servers[pick].port;
  needPassword_ = servers[pick].needsPassword;
  std::printf("Found \"%s\" at %s:%u\n", servers[pick].name.c_str(), opt_.host.c_str(), opt_.port);
  return true;
}

bool Client::chooseNick(bool tty) {
  if (!opt_.nick.empty()) {
    if (validNick(opt_.nick)) return true;
    std::fprintf(stderr, "Invalid nickname \"%s\": use 1-20 characters A-Z a-z 0-9 _ - (no spaces or accents)\n",
                 sanitizeText(opt_.nick).c_str());
    return false;
  }
  const char* u = std::getenv("USER");
  std::string guess = u ? u : "";
  if (!validNick(guess)) guess = "guest";
  if (!tty) {
    opt_.nick = guess;
    return true;
  }
  while (true) {
    std::string l;
    if (!promptLine("Nickname [" + guess + "]: ", l)) return false;
    l = trim(l);
    opt_.nick = l.empty() ? guess : l;
    if (validNick(opt_.nick)) return true;
    std::printf("Nicknames are 1-20 characters: letters A-Z, digits, _ and - (no spaces or accents).\n");
  }
}

// Waits for the server's answer to HELLO: WELCOME or ERR.
bool Client::readReply(LineBuffer& inbuf, std::vector<std::string>& reply) {
  int64_t deadline = nowMs() + kLoginTimeoutMs;
  std::string l;
  while (true) {
    while (inbuf.next(l)) {
      if (l.empty()) continue;
      auto f = decode(l);
      if (f[0] == "WELCOME" || f[0] == "ERR") {
        reply = f;
        return true;
      }
    }
    int left = static_cast<int>(deadline - nowMs());
    if (left <= 0) return false;
    pollfd p{fd_, POLLIN, 0};
    int n = pollFds(&p, 1, left);
    if (n < 0 && errno != EINTR) return false;
    if (n <= 0) continue;
    char buf[4096];
    ssize_t k = ::recv(fd_, buf, sizeof buf, 0);
    if (k <= 0) return false;
    inbuf.append(buf, static_cast<size_t>(k));
    if (inbuf.overflow()) return false;
  }
}

bool Client::connectAndLogin(bool tty, LineBuffer& inbuf, std::vector<std::string>& welcome) {
  if (needPassword_ && opt_.password.empty() && tty && !promptLine("Password: ", opt_.password, false)) return false;
  for (int attempt = 1;; ++attempt) {
    std::printf("Connecting to %s:%u...\n", opt_.host.c_str(), opt_.port);
    std::fflush(stdout);
    std::string e;
    fd_ = tcpConnect(opt_.host, opt_.port, kConnectTimeoutMs, e);
    if (fd_ < 0) {
      std::fprintf(stderr, "Could not connect to %s:%u: %s\n", opt_.host.c_str(), opt_.port, e.c_str());
      return false;
    }
    inbuf = LineBuffer();
    send({"HELLO", std::to_string(kProtocolVersion), opt_.nick, opt_.password});
    std::vector<std::string> reply;
    bool got = readReply(inbuf, reply);
    if (got && reply[0] == "WELCOME") {
      welcome = reply;
      return true;
    }
    ::close(fd_);
    fd_ = -1;
    if (!got) {
      std::fprintf(stderr, "%s:%u did not answer the login - is it an schat server?\n", opt_.host.c_str(), opt_.port);
      return false;
    }
    std::string code = reply.size() > 1 ? reply[1] : "";
    std::string msg = sanitizeText(reply.size() > 2 ? reply[2] : "Login refused");
    if (code == "PASSWORD" && tty && attempt <= 3) {
      std::printf("%s\n", opt_.password.empty() ? "This server needs a password." : msg.c_str());
      if (!promptLine("Password: ", opt_.password, false)) return false;
      continue;
    }
    std::fprintf(stderr, "%s\n", msg.c_str());
    return false;
  }
}

int Client::run() {
  std::signal(SIGPIPE, SIG_IGN);
  bool tty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
  if (opt_.host.empty() && !findServer(tty)) return 1;
  if (!chooseNick(tty)) return 1;
  opt_.room = normalizeRoom(opt_.room);
  if (!validRoom(opt_.room)) {
    std::fprintf(stderr, "Invalid room \"%s\": room names look like #name (a-z, 0-9, _ -)\n",
                 sanitizeText(opt_.room).c_str());
    return 1;
  }
  LineBuffer inbuf;
  std::vector<std::string> welcome;
  if (!connectAndLogin(tty, inbuf, welcome)) return 1;

  // Only now take over the terminal: all prompts above ran in normal mode.
  ed_ = std::make_unique<LineEditor>(tty);
  ed_->setCompleter([this](const std::string& w, bool f) { return complete(w, f); });
  updatePrompt();
  lastRefill_ = nowMs();
  handleServer(welcome);
  std::string l;
  while (running_ && inbuf.next(l))
    if (!l.empty()) handleServer(decode(l));

  int64_t lastPing = nowMs(), byeDeadline = 0;
  bool stdinOpen = true;
  while (running_) {
    processInput();
    if (!running_) break;
    // Piped input finished: make sure the server has handled every line, then leave.
    if (!stdinOpen && input_.empty() && byeToken_.empty()) {
      byeToken_ = "bye-" + std::to_string(nowMs());
      send({"PING", byeToken_});
      byeDeadline = nowMs() + 5000;
    }
    if (!byeToken_.empty() && (byeAcked_ || nowMs() > byeDeadline)) {
      send({"QUIT", ""});
      break;
    }
    int timeout = 1000;
    if (joinedOnce_ && !input_.empty()) timeout = std::min(timeout, msUntilToken());
    if (!byeToken_.empty()) timeout = std::min(timeout, 50);
    pollfd p[2] = {{fd_, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}};
    int n = pollFds(p, stdinOpen ? 2 : 1, timeout);
    if (n < 0 && errno != EINTR) {
      error(std::string("poll failed: ") + std::strerror(errno));
      exitCode_ = 1;
      break;
    }
    ed_->checkSignals();
    if (nowMs() - lastPing > 30000) {
      send({"PING", "keepalive"});
      lastPing = nowMs();
    }
    if (n > 0 && (p[0].revents & (POLLIN | POLLHUP | POLLERR))) {
      char buf[65536];
      ssize_t k = ::recv(fd_, buf, sizeof buf, 0);
      if (k < 0 && (errno == EINTR || errno == EAGAIN)) {
        // try again next round
      } else if (k <= 0) {
        error("Disconnected from server");
        exitCode_ = 1;
        break;
      } else {
        inbuf.append(buf, static_cast<size_t>(k));
        if (inbuf.overflow()) {
          error("The server sent an oversized message - disconnecting");
          exitCode_ = 1;
          break;
        }
        while (running_ && inbuf.next(l))
          if (!l.empty()) handleServer(decode(l));
      }
    }
    if (n > 0 && stdinOpen && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
      char buf[4096];
      ssize_t k = ::read(STDIN_FILENO, buf, sizeof buf);
      if (k < 0 && (errno == EINTR || errno == EAGAIN)) {
        // try again next round
      } else if (k <= 0) {
        stdinOpen = false;
        if (ed_->interactive()) input_.push_back("/quit");
      } else {
        std::vector<std::string> lines;
        ed_->feed(buf, static_cast<size_t>(k), lines);
        for (auto& x : lines) input_.push_back(x);
      }
    }
  }
  ed_->finish();
  if (fd_ >= 0) {
    ::shutdown(fd_, SHUT_WR);
    ::close(fd_);
  }
  std::printf("Bye!\n");
  return exitCode_;
}

}  // namespace

int runClient(ClientOptions opt) { return Client(std::move(opt)).run(); }

}  // namespace schat
