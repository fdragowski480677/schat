#include "server.h"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "net.h"
#include "protocol.h"

namespace schat {
namespace {

volatile std::sig_atomic_t g_stop = 0;
void onStop(int) { g_stop = 1; }

constexpr int64_t kIdleTimeoutMs = 120000;      // drop silent clients after 2 min
constexpr int64_t kHelloTimeoutMs = 15000;      // must say HELLO within 15 s
constexpr size_t kMaxOutBuf = 64u * 1024 * 1024;
constexpr size_t kMaxReadPerEvent = 1u << 20;   // then let other clients have a turn
constexpr size_t kMaxPreLoginBytes = 64 * 1024; // before HELLO only small lines are accepted
constexpr size_t kMaxRooms = 256;
constexpr int kMaxIgnoredCommands = 500;        // sustained flooding disconnects

// Token-bucket rate limiter.
struct Bucket {
  double tokens, burst, rate;
  int64_t last;
  Bucket(double b, double r) : tokens(b), burst(b), rate(r), last(nowMs()) {}
  bool take() {
    int64_t now = nowMs();
    tokens = std::min(burst, tokens + static_cast<double>(now - last) / 1000.0 * rate);
    last = now;
    if (tokens < 1) return false;
    tokens -= 1;
    return true;
  }
};

struct Conn {
  int fd = -1;
  std::string addr;
  std::string nick;  // empty until HELLO accepted
  LineBuffer in;
  std::string out;
  size_t outOff = 0;  // bytes of `out` already sent
  std::set<std::string> rooms;
  int64_t connectedMs = 0, lastSeenMs = 0, joinedAt = 0, lastFloodErr = 0;
  Bucket chat{12, 3};    // chat messages: 12 at once, then 3 per second
  Bucket cmds{100, 50};  // any command at all
  int ignored = 0;       // commands refused for flooding
  bool closing = false;  // flush output, then close
  std::string away;
  size_t pendingOut() const { return out.size() - outOff; }
};

struct Room {
  std::string topic;
  std::string topicBy;
  std::set<int> members;
  std::deque<std::string> history;  // encoded lines
  int64_t lastActive = 0;
};

class Server {
 public:
  explicit Server(const ServerOptions& o);
  int run();

 private:
  void log(const std::string& line);
  void console(const std::string& s);
  void accept();
  void readFrom(Conn& c);
  void processLines(Conn& c);
  bool writeTo(Conn& c);  // false on a broken connection
  void handle(Conn& c, const std::vector<std::string>& f);
  void handleConsole(const std::string& line);
  void handleDiscovery();
  void drop(int fd, const std::string& reason);
  void send(Conn& c, const std::vector<std::string>& f) { queue(c, encode(f)); }
  void queue(Conn& c, const std::string& line);
  void err(Conn& c, const std::string& code, const std::string& msg) { send(c, {"ERR", code, msg}); }
  void info(Conn& c, const std::string& msg) { send(c, {"INFO", msg}); }
  bool flooded(Conn& c);  // true when the connection was dropped
  void toRoom(const std::string& room, const std::string& line, int except = -1);
  void toAll(const std::string& line, int except = -1);
  void join(Conn& c, const std::string& room);
  bool part(Conn& c, const std::string& room, const std::string& reason, bool quit);
  bool makeRoomFor(const std::string& room);
  void addHistory(Room& r, const std::string& line);
  Conn* byNick(const std::string& nick);
  std::string uniqueNick(const std::string& want);
  size_t userCount() const;
  void sendWho(Conn& c, const std::string& room);
  void sendRooms(Conn& c);

  ServerOptions opt_;
  int listenFd_ = -1, udpFd_ = -1;
  bool stdinOpen_ = true;
  int64_t acceptPausedUntil_ = 0;
  std::map<int, std::unique_ptr<Conn>> conns_;
  std::map<std::string, Room> rooms_;
  std::ofstream logf_;
  int64_t started_ = 0;
  LineBuffer stdinBuf_;
  std::string instanceId_;
  std::string advertisedHost_;  // put in discovery replies when bound to one address
  Bucket discoveryReplies_{50, 20};
};

Server::Server(const ServerOptions& o) : opt_(o) {
  opt_.name = truncateUtf8(sanitizeText(opt_.name), 40);
  if (opt_.name.empty()) opt_.name = "schat";
  opt_.motd = truncateUtf8(sanitizeText(opt_.motd), 500);
  std::random_device rd;
  char id[24];
  std::snprintf(id, sizeof id, "%08x%08x", static_cast<unsigned>(rd()), static_cast<unsigned>(rd()));
  instanceId_ = id;
}

void Server::console(const std::string& s) {
  std::printf("%s %s\n", clockStr(nowSec()).c_str(), s.c_str());
  std::fflush(stdout);
}

void Server::log(const std::string& line) {
  if (logf_.is_open()) {
    logf_ << '[' << dateTimeStr(nowSec()) << "] " << line << '\n';
    logf_.flush();
  }
}

size_t Server::userCount() const {
  size_t n = 0;
  for (auto& [fd, c] : conns_)
    if (!c->nick.empty()) ++n;
  return n;
}

Conn* Server::byNick(const std::string& nick) {
  std::string l = lower(nick);
  for (auto& [fd, c] : conns_)
    if (!c->nick.empty() && lower(c->nick) == l) return c.get();
  return nullptr;
}

std::string Server::uniqueNick(const std::string& want) {
  if (!byNick(want) && lower(want) != "server") return want;
  for (int i = 2;; ++i) {
    std::string suffix = "_" + std::to_string(i);
    std::string n = want.substr(0, 20 - suffix.size()) + suffix;
    if (!byNick(n)) return n;
  }
}

void Server::queue(Conn& c, const std::string& line) {
  if (c.fd < 0 || c.closing) return;
  if (c.outOff > 0 && c.outOff >= c.out.size() / 2) {  // drop sent bytes: amortised O(1)
    c.out.erase(0, c.outOff);
    c.outOff = 0;
  }
  c.out += line;
  if (c.pendingOut() > kMaxOutBuf) {  // far too slow to keep up: disconnect
    c.out.clear();
    c.outOff = 0;
    c.closing = true;
  }
}

void Server::toRoom(const std::string& room, const std::string& line, int except) {
  auto it = rooms_.find(room);
  if (it == rooms_.end()) return;
  for (int fd : it->second.members)
    if (fd != except) queue(*conns_.at(fd), line);
}

void Server::toAll(const std::string& line, int except) {
  for (auto& [fd, c] : conns_)
    if (fd != except && !c->nick.empty()) queue(*c, line);
}

void Server::addHistory(Room& r, const std::string& line) {
  if (opt_.historySize == 0) return;
  r.history.push_back(line);
  while (r.history.size() > opt_.historySize) r.history.pop_front();
}

bool Server::flooded(Conn& c) {
  int fd = c.fd;
  if (++c.ignored > kMaxIgnoredCommands) {
    drop(fd, "flooding");
    return true;
  }
  int64_t now = nowMs();
  if (now - c.lastFloodErr >= 1000) {
    c.lastFloodErr = now;
    err(c, "FLOOD", "You are sending too fast - slow down");
  }
  return false;
}

void Server::sendWho(Conn& c, const std::string& room) {
  auto it = rooms_.find(room);
  if (it == rooms_.end()) { err(c, "NOROOM", "No such room " + room); return; }
  std::vector<std::string> f = {"WHO", room};
  for (int fd : it->second.members) {
    auto& m = *conns_.at(fd);
    f.push_back(m.nick + (m.away.empty() ? "" : " (away)"));
  }
  send(c, f);
}

void Server::sendRooms(Conn& c) {
  std::vector<std::string> f = {"ROOMS"};
  for (auto& [name, r] : rooms_) f.push_back(name + " " + std::to_string(r.members.size()) + " " + r.topic);
  send(c, f);
}

// At the room limit, forget the empty room that has been quiet the longest.
bool Server::makeRoomFor(const std::string& room) {
  if (rooms_.count(room) || rooms_.size() < kMaxRooms) return true;
  auto victim = rooms_.end();
  for (auto it = rooms_.begin(); it != rooms_.end(); ++it) {
    if (!it->second.members.empty() || it->first == kDefaultRoom) continue;
    if (victim == rooms_.end() || it->second.lastActive < victim->second.lastActive) victim = it;
  }
  if (victim == rooms_.end()) return false;
  log("forgetting empty room " + victim->first + " to make space");
  rooms_.erase(victim);
  return true;
}

void Server::join(Conn& c, const std::string& room) {
  if (!validRoom(room)) { err(c, "BADROOM", "Room names look like #name (a-z, 0-9, _ -, max 24)"); return; }
  if (c.rooms.count(room)) { send(c, {"SWITCH", room}); return; }
  if (c.rooms.size() >= 20) { err(c, "FULL", "You are in too many rooms"); return; }
  if (!makeRoomFor(room)) { err(c, "FULL", "Too many rooms on this server"); return; }
  Room& r = rooms_[room];
  r.members.insert(c.fd);
  r.lastActive = nowSec();
  c.rooms.insert(room);
  toRoom(room, encode({"JOINED", room, std::to_string(nowSec()), c.nick}));
  if (!r.history.empty()) {
    send(c, {"HISTORY_BEGIN", room, std::to_string(r.history.size())});
    for (auto& h : r.history) queue(c, h);
    send(c, {"HISTORY_END", room});
  }
  if (!r.topic.empty()) send(c, {"TOPIC", room, r.topicBy, r.topic});
  sendWho(c, room);
  log(room + " -> " + c.nick + " joined");
}

bool Server::part(Conn& c, const std::string& room, const std::string& reason, bool quit) {
  auto it = rooms_.find(room);
  if (it == rooms_.end() || !c.rooms.count(room)) {
    if (!quit) err(c, "NOTIN", "You are not in " + room);
    return false;
  }
  if (!quit) toRoom(room, encode({"PARTED", room, std::to_string(nowSec()), c.nick, reason}));
  it->second.members.erase(c.fd);
  it->second.lastActive = nowSec();
  c.rooms.erase(room);
  // Forget empty rooms that hold nothing worth keeping, except the lobby.
  if (it->second.members.empty() && it->second.history.empty() && it->second.topic.empty() && room != kDefaultRoom)
    rooms_.erase(it);
  if (!quit) log(room + " <- " + c.nick + " left (" + reason + ")");
  return true;
}

void Server::drop(int fd, const std::string& reason) {
  auto it = conns_.find(fd);
  if (it == conns_.end()) return;
  Conn& c = *it->second;
  if (!c.nick.empty()) {
    // Everyone hears about it, so nobody's /r or /ignore keeps pointing at a free name.
    toAll(encode({"QUIT", std::to_string(nowSec()), c.nick, reason}), fd);
    for (auto r : std::set<std::string>(c.rooms)) part(c, r, reason, true);
    console(c.nick + " (" + c.addr + ") disconnected: " + reason);
    log(c.nick + " disconnected: " + reason);
  }
  ::close(fd);
  conns_.erase(it);
}

void Server::accept() {
  sockaddr_in a{};
  socklen_t l = sizeof a;
  int fd = ::accept(listenFd_, (sockaddr*)&a, &l);
  if (fd < 0) {
    if (errno == EMFILE || errno == ENFILE) acceptPausedUntil_ = nowMs() + 1000;  // out of file descriptors
    return;
  }
  if (conns_.size() >= opt_.maxClients) {
    sendAll(fd, encode({"ERR", "FULL", "Server is full"}));
    ::close(fd);
    return;
  }
  setNonBlocking(fd);
  auto c = std::make_unique<Conn>();
  c->fd = fd;
  c->addr = peerAddress(fd);
  c->connectedMs = c->lastSeenMs = nowMs();
  conns_[fd] = std::move(c);
}

void Server::readFrom(Conn& c) {
  int fd = c.fd;
  char buf[65536];
  size_t total = 0;
  while (total < kMaxReadPerEvent) {
    ssize_t n = ::recv(fd, buf, sizeof buf, 0);
    if (n > 0) {
      c.in.append(buf, static_cast<size_t>(n));
      total += static_cast<size_t>(n);
      c.lastSeenMs = nowMs();
      if (static_cast<size_t>(n) < sizeof buf) break;
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
    if (n == 0) processLines(c);  // handle what arrived before the close
    if (conns_.count(fd)) drop(fd, n == 0 ? "connection closed" : "connection error");
    return;
  }
  if (c.in.overflow() || (c.nick.empty() && c.in.pending() > kMaxPreLoginBytes)) {
    drop(fd, "message too large");
    return;
  }
  processLines(c);
}

void Server::processLines(Conn& c) {
  int fd = c.fd;
  std::string line;
  while (conns_.count(fd) && !c.closing && c.in.next(line)) {
    if (line.empty()) continue;
    handle(c, decode(line));
  }
}

bool Server::writeTo(Conn& c) {
  while (c.pendingOut() > 0) {
    ssize_t n = ::send(c.fd, c.out.data() + c.outOff, c.pendingOut(), MSG_NOSIGNAL);
    if (n > 0) { c.outOff += static_cast<size_t>(n); continue; }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
    return false;
  }
  c.out.clear();
  c.outOff = 0;
  return true;
}

void Server::handle(Conn& c, const std::vector<std::string>& f) {
  const std::string& cmd = f[0];
  auto arg = [&](size_t i) -> const std::string& {
    static const std::string empty;
    return i < f.size() ? f[i] : empty;
  };
  // User-supplied text: no control characters, bounded length.
  auto clean = [&](size_t i, size_t max) { return truncateUtf8(sanitizeText(arg(i)), max); };
  auto roomArg = [&](size_t i) { return normalizeRoom(truncateUtf8(arg(i), 64)); };
  int fd = c.fd;

  if (!c.cmds.take()) { flooded(c); return; }
  if (cmd == "PING") { send(c, {"PONG", truncateUtf8(arg(1), 64)}); return; }

  if (c.nick.empty()) {
    if (cmd != "HELLO") { err(c, "AUTH", "Say HELLO first"); c.closing = true; return; }
    // HELLO <protocol> <nick> <password>
    if (std::atoi(arg(1).c_str()) != kProtocolVersion) {
      err(c, "VERSION", "Protocol mismatch: server speaks v" + std::to_string(kProtocolVersion));
      c.closing = true; return;
    }
    if (!opt_.password.empty() && arg(3) != opt_.password) {
      err(c, "PASSWORD", "Wrong password");
      console("rejected " + c.addr + ": wrong password");
      c.closing = true; return;
    }
    if (!validNick(arg(2))) {
      err(c, "BADNICK", "Nicknames: 1-20 chars of A-Z a-z 0-9 _ -");
      c.closing = true; return;
    }
    c.nick = uniqueNick(arg(2));
    c.joinedAt = nowSec();
    send(c, {"WELCOME", c.nick, opt_.name, opt_.motd, kVersion, std::to_string(userCount())});
    console(c.nick + " connected from " + c.addr);
    log(c.nick + " connected from " + c.addr);
    return;
  }

  static const std::set<std::string> chatty = {"MSG", "ME", "PRIV", "FILE", "NICK", "TOPIC", "JOIN"};
  if (chatty.count(cmd) && !c.chat.take()) { flooded(c); return; }

  if (cmd == "MSG" || cmd == "ME") {  // MSG <room> <text>
    std::string room = truncateUtf8(arg(1), 64);
    if (!c.rooms.count(room)) { err(c, "NOTIN", "You are not in " + sanitizeText(room)); return; }
    std::string text = sanitizeText(arg(2));
    if (text.find_first_not_of(' ') == std::string::npos) return;
    if (text.size() > kMaxText) { err(c, "TOOLONG", "Message too long (max " + std::to_string(kMaxText) + " bytes)"); return; }
    std::string line = encode({cmd, room, std::to_string(nowSec()), c.nick, text});
    Room& r = rooms_[room];
    addHistory(r, line);
    r.lastActive = nowSec();
    toRoom(room, line);
    log(room + (cmd == "ME" ? " * " + c.nick + " " : " <" + c.nick + "> ") + text);
  } else if (cmd == "PRIV") {  // PRIV <nick> <text>
    Conn* t = byNick(arg(1));
    if (!t) { err(c, "NONICK", "No such user " + clean(1, 20)); return; }
    std::string text = sanitizeText(arg(2));
    if (text.find_first_not_of(' ') == std::string::npos) return;
    if (text.size() > kMaxText) { err(c, "TOOLONG", "Message too long (max " + std::to_string(kMaxText) + " bytes)"); return; }
    std::string line = encode({"PRIV", std::to_string(nowSec()), c.nick, t->nick, text});
    queue(*t, line);
    if (t != &c) queue(c, line);
    if (!t->away.empty()) info(c, t->nick + " is away: " + t->away);
  } else if (cmd == "JOIN") {
    join(c, roomArg(1));
  } else if (cmd == "PART") {
    std::string room = roomArg(1), reason = clean(2, kMaxReason);
    if (part(c, room, reason.empty() ? "left" : reason, false)) send(c, {"PARTOK", room});
  } else if (cmd == "NICK") {
    const std::string& want = arg(1);
    if (!validNick(want)) { err(c, "BADNICK", "Nicknames: 1-20 chars of A-Z a-z 0-9 _ -"); return; }
    Conn* other = byNick(want);
    if ((other && other != &c) || lower(want) == "server") { err(c, "NICKUSED", want + " is already taken"); return; }
    std::string old = c.nick;
    c.nick = want;
    toAll(encode({"NICK", old, want}));
    log(old + " is now known as " + want);
  } else if (cmd == "WHO") {
    sendWho(c, roomArg(1));
  } else if (cmd == "ROOMS") {
    sendRooms(c);
  } else if (cmd == "USERS") {
    std::vector<std::string> out = {"USERS"};
    for (auto& [ofd, o] : conns_)
      if (!o->nick.empty()) out.push_back(o->nick + (o->away.empty() ? "" : " (away)"));
    send(c, out);
  } else if (cmd == "WHOIS") {
    Conn* t = byNick(arg(1));
    if (!t) { err(c, "NONICK", "No such user " + clean(1, 20)); return; }
    std::string rooms;
    for (auto& r : t->rooms) rooms += r + " ";
    send(c, {"WHOIS", t->nick, t->addr, std::to_string(t->joinedAt), rooms, t->away});
  } else if (cmd == "TOPIC") {  // TOPIC <room> [text]
    std::string room = roomArg(1);
    if (!c.rooms.count(room)) { err(c, "NOTIN", "You are not in " + sanitizeText(room)); return; }
    Room& r = rooms_[room];
    if (f.size() < 3) {
      if (r.topic.empty()) info(c, room + " has no topic");
      else send(c, {"TOPIC", room, r.topicBy, r.topic});
      return;
    }
    std::string text = sanitizeText(arg(2));
    if (text.size() > kMaxTopic) { err(c, "TOOLONG", "Topic too long (max " + std::to_string(kMaxTopic) + " bytes)"); return; }
    r.topic = text;
    r.topicBy = c.nick;
    toRoom(room, encode({"TOPIC", room, c.nick, text}));
    log(room + " topic set by " + c.nick + ": " + text);
  } else if (cmd == "AWAY") {
    c.away = clean(1, kMaxReason);
    info(c, c.away.empty() ? "You are back" : "You are marked away: " + c.away);
  } else if (cmd == "FILE") {  // FILE <nick> <name> <size> <base64>
    Conn* t = byNick(arg(1));
    if (!t) { err(c, "NONICK", "No such user " + clean(1, 20)); return; }
    std::string name = clean(2, kMaxFileName);
    if (name.empty()) name = "file";
    const std::string& sizeText = arg(3);
    const std::string& data = arg(4);
    char* end = nullptr;
    unsigned long long size = std::strtoull(sizeText.c_str(), &end, 10);
    if (sizeText.empty() || *end || size > kMaxFile || data.size() != (size + 2) / 3 * 4) {
      err(c, "BADFILE", "File rejected: too large (max " + humanSize(kMaxFile) + ") or damaged");
      return;
    }
    queue(*t, encode({"FILE", std::to_string(nowSec()), c.nick, name, std::to_string(size), data}));
    info(c, "Sent " + name + " (" + humanSize(size) + ") to " + t->nick);
    log(c.nick + " sent file " + name + " to " + t->nick);
  } else if (cmd == "QUIT") {
    std::string reason = clean(1, kMaxReason);
    drop(fd, reason.empty() ? "quit" : "quit: " + reason);
  } else {
    err(c, "UNKNOWN", "Unknown command " + clean(0, 20));
  }
}

void Server::handleDiscovery() {
  char buf[512];
  sockaddr_in from{};
  socklen_t fl = sizeof from;
  ssize_t n = ::recvfrom(udpFd_, buf, sizeof buf, 0, (sockaddr*)&from, &fl);
  if (n <= 0) return;
  std::string line(buf, static_cast<size_t>(n));
  if (line.rfind("SCHAT_DISCOVER", 0) != 0 || !discoveryReplies_.take()) return;
  std::string reply = encode({"SCHAT_HERE", std::to_string(kProtocolVersion), opt_.name,
                              std::to_string(opt_.port), std::to_string(userCount()),
                              opt_.password.empty() ? "0" : "1", kVersion, instanceId_, advertisedHost_});
  ::sendto(udpFd_, reply.data(), reply.size(), 0, (sockaddr*)&from, fl);
}

void Server::handleConsole(const std::string& line) {
  if (line.empty()) return;
  std::string cmd = line, rest;
  size_t sp = line.find(' ');
  if (sp != std::string::npos) {
    cmd = line.substr(0, sp);
    rest = line.substr(sp + 1);
  }
  if (cmd == "/help") {
    console("Console commands:\n"
            "  /users                  list connected users\n"
            "  /rooms                  list rooms\n"
            "  /say <text>             announce to everyone\n"
            "  /kick <nick> [reason]   disconnect a user\n"
            "  /topic <#room> <text>   set a room topic\n"
            "  /motd <text>            change the message of the day\n"
            "  /stats                  uptime and counters\n"
            "  /quit                   shut the server down");
  } else if (cmd == "/users") {
    for (auto& [fd, c] : conns_)
      if (!c->nick.empty()) {
        std::string rs;
        for (auto& r : c->rooms) rs += r + " ";
        console("  " + c->nick + "  " + c->addr + "  " + rs);
      }
    console(std::to_string(userCount()) + " user(s)");
  } else if (cmd == "/rooms") {
    for (auto& [n, r] : rooms_) console("  " + n + "  " + std::to_string(r.members.size()) + " user(s)  " + r.topic);
  } else if (cmd == "/say") {
    std::string text = sanitizeText(rest);
    toAll(encode({"ANNOUNCE", std::to_string(nowSec()), text}));
    log("ANNOUNCE " + text);
    console("announced: " + text);
  } else if (cmd == "/kick") {
    std::string nick = rest, reason = "kicked by server";
    size_t s2 = rest.find(' ');
    if (s2 != std::string::npos) {
      nick = rest.substr(0, s2);
      reason = "kicked: " + sanitizeText(rest.substr(s2 + 1));
    }
    Conn* t = byNick(nick);
    if (!t) { console("no such user " + sanitizeText(nick)); return; }
    int fd = t->fd;
    err(*t, "KICKED", reason);
    writeTo(*t);
    drop(fd, reason);
  } else if (cmd == "/topic") {
    size_t s2 = rest.find(' ');
    std::string room = normalizeRoom(rest.substr(0, s2));
    std::string text = s2 == std::string::npos ? "" : truncateUtf8(sanitizeText(rest.substr(s2 + 1)), kMaxTopic);
    if (!validRoom(room)) { console("bad room name"); return; }
    if (!makeRoomFor(room)) { console("too many rooms"); return; }
    rooms_[room].topic = text;
    rooms_[room].topicBy = "server";
    toRoom(room, encode({"TOPIC", room, "server", text}));
  } else if (cmd == "/motd") {
    opt_.motd = truncateUtf8(sanitizeText(rest), 500);
    console("motd set");
  } else if (cmd == "/stats") {
    int64_t up = nowSec() - started_;
    console("uptime " + std::to_string(up / 3600) + "h " + std::to_string(up / 60 % 60) + "m, " +
            std::to_string(conns_.size()) + " connection(s), " + std::to_string(rooms_.size()) + " room(s)");
  } else if (cmd == "/quit") {
    g_stop = 1;
  } else {
    console("unknown command, try /help");
  }
}

int Server::run() {
  std::string e;
  listenFd_ = tcpListen(opt_.port, opt_.bindAddr, e);
  if (listenFd_ < 0) {
    std::fprintf(stderr, "error: cannot listen on port %u: %s\n", opt_.port, e.c_str());
    return 1;
  }
  setNonBlocking(listenFd_);
  bool localOnly = !opt_.bindAddr.empty() && isLoopbackAddress(opt_.bindAddr);
  if (opt_.discovery) {
    // Bound to loopback: answer probes from this machine only. Bound to one LAN
    // address: answer everywhere but tell clients which address to use.
    if (!opt_.bindAddr.empty() && !localOnly) advertisedHost_ = opt_.bindAddr;
    udpFd_ = udpSocket(opt_.discoveryPort, false, localOnly ? opt_.bindAddr : "", e);
    if (udpFd_ < 0)
      std::fprintf(stderr, "warning: discovery disabled (UDP port %u: %s)\n", opt_.discoveryPort, e.c_str());
  }
  if (!opt_.logFile.empty()) {
    logf_.open(opt_.logFile, std::ios::app);
    if (!logf_) std::fprintf(stderr, "warning: cannot open log file %s\n", opt_.logFile.c_str());
  }
  std::signal(SIGINT, onStop);
  std::signal(SIGTERM, onStop);
  std::signal(SIGPIPE, SIG_IGN);
  started_ = nowSec();
  rooms_[kDefaultRoom].lastActive = started_;

  const char* b = opt_.color ? "\033[1;32m" : "";
  const char* r = opt_.color ? "\033[0m" : "";
  std::printf("%sschat server \"%s\" v%s%s\n", b, opt_.name.c_str(), kVersion, r);
  std::printf("  listening on TCP port %u%s\n", opt_.port, opt_.password.empty() ? "" : " (password required)");
  if (!opt_.bindAddr.empty()) std::printf("  connect with:  schat client %s:%u\n", opt_.bindAddr.c_str(), opt_.port);
  else
    for (auto& ip : localIPv4Addresses()) std::printf("  connect with:  schat client %s:%u\n", ip.c_str(), opt_.port);
  if (udpFd_ >= 0 && localOnly)
    std::printf("  discovery answers on this machine only (bound to %s)\n", opt_.bindAddr.c_str());
  else if (udpFd_ >= 0)
    std::printf("  LAN discovery on UDP port %u (clients can just run: schat client)\n", opt_.discoveryPort);
  std::printf("  type /help for console commands, Ctrl-C to stop\n\n");
  std::fflush(stdout);
  log("server started on port " + std::to_string(opt_.port));

  while (!g_stop) {
    std::vector<pollfd> pfds;
    if (nowMs() >= acceptPausedUntil_) pfds.push_back({listenFd_, POLLIN, 0});
    if (udpFd_ >= 0) pfds.push_back({udpFd_, POLLIN, 0});
    if (stdinOpen_) pfds.push_back({STDIN_FILENO, POLLIN, 0});
    size_t base = pfds.size();
    for (auto& [fd, c] : conns_)
      pfds.push_back({fd, static_cast<short>(POLLIN | (c->pendingOut() ? POLLOUT : 0)), 0});

    int n = pollFds(pfds.data(), pfds.size(), 1000);
    if (n < 0 && errno != EINTR) break;

    for (size_t i = 0; i < base; ++i) {
      if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
      if (pfds[i].fd == listenFd_) {
        accept();
      } else if (pfds[i].fd == udpFd_) {
        handleDiscovery();
      } else {
        char buf[4096];
        ssize_t k = ::read(STDIN_FILENO, buf, sizeof buf);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { stdinOpen_ = false; continue; }
        stdinBuf_.append(buf, static_cast<size_t>(k));
        std::string l;
        while (stdinBuf_.next(l)) handleConsole(l);
      }
    }
    for (size_t i = base; i < pfds.size(); ++i) {
      int fd = pfds[i].fd;
      if (!conns_.count(fd)) continue;
      if (pfds[i].revents & (POLLIN | POLLHUP)) readFrom(*conns_[fd]);
      if (!conns_.count(fd)) continue;
      if (pfds[i].revents & (POLLERR | POLLNVAL)) { drop(fd, "connection error"); continue; }
      if (conns_[fd]->pendingOut() && !writeTo(*conns_[fd])) drop(fd, "write error");
    }

    // Close finished and idle connections.
    int64_t now = nowMs();
    std::vector<std::pair<int, std::string>> doomed;
    for (auto& [fd, c] : conns_) {
      if (c->closing && c->pendingOut() == 0) doomed.push_back({fd, "closed"});
      else if (c->nick.empty() && now - c->connectedMs > kHelloTimeoutMs) doomed.push_back({fd, "no hello"});
      else if (now - c->lastSeenMs > kIdleTimeoutMs) doomed.push_back({fd, "ping timeout"});
    }
    for (auto& [fd, why] : doomed) {
      if (conns_.count(fd)) writeTo(*conns_[fd]);
      drop(fd, why);
    }
  }

  // Say goodbye without modifying conns_ while walking it.
  std::string bye = encode({"ERR", "SHUTDOWN", "Server is shutting down"});
  for (auto& [fd, c] : conns_) {
    c->closing = false;
    queue(*c, bye);
    writeTo(*c);
  }
  for (auto& [fd, c] : conns_) ::close(fd);
  conns_.clear();
  ::close(listenFd_);
  if (udpFd_ >= 0) ::close(udpFd_);
  log("server stopped");
  std::printf("\nserver stopped\n");
  return 0;
}

}  // namespace

int runServer(const ServerOptions& opt) { return Server(opt).run(); }

}  // namespace schat
