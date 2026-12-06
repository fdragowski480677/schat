#include "discovery.h"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "net.h"
#include "protocol.h"

namespace schat {

std::vector<ServerInfo> discoverServers(uint16_t discoveryPort, int timeoutMs) {
  std::vector<ServerInfo> found;
  std::string err;
  int fd = udpSocket(0, true, "", err);
  if (fd < 0) {
    std::fprintf(stderr, "discovery: %s\n", err.c_str());
    return found;
  }
  std::string probe = encode({"SCHAT_DISCOVER", std::to_string(kProtocolVersion)});
  for (const auto& b : broadcastAddresses()) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(discoveryPort);
    inet_pton(AF_INET, b.c_str(), &a.sin_addr);
    ::sendto(fd, probe.data(), probe.size(), 0, (sockaddr*)&a, sizeof a);
  }
  int64_t deadline = nowMs() + timeoutMs;
  while (true) {
    int left = static_cast<int>(deadline - nowMs());
    if (left <= 0) break;
    pollfd p{fd, POLLIN, 0};
    int n = ::poll(&p, 1, left);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    char buf[2048];
    sockaddr_in from{};
    socklen_t fl = sizeof from;
    ssize_t k = ::recvfrom(fd, buf, sizeof buf, 0, (sockaddr*)&from, &fl);
    if (k <= 0) continue;
    std::string line(buf, static_cast<size_t>(k));
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    auto f = decode(line);
    if (f.size() < 7 || f[0] != "SCHAT_HERE") continue;
    char* end = nullptr;
    long port = std::strtol(f[3].c_str(), &end, 10);
    if (f[3].empty() || *end || port < 1 || port > 65535) continue;

    ServerInfo s;
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
    s.host = ip;
    in_addr advertised{};
    if (f.size() > 8 && inet_pton(AF_INET, f[8].c_str(), &advertised) == 1) s.host = f[8];
    s.port = static_cast<uint16_t>(port);
    s.name = truncateUtf8(sanitizeText(f[2]), 40);
    if (s.name.empty()) s.name = "(unnamed)";
    s.users = std::max(0, std::atoi(f[4].c_str()));
    s.needsPassword = f[5] == "1";
    s.version = truncateUtf8(sanitizeText(f[6]), 16);
    s.id = f.size() > 7 ? truncateUtf8(sanitizeText(f[7]), 32) : "";

    bool dup = false;
    for (auto& o : found) {
      bool same = !s.id.empty() ? o.id == s.id
                                : o.id.empty() && o.name == s.name && o.port == s.port &&
                                      (o.host == s.host || o.host == "127.0.0.1" || s.host == "127.0.0.1");
      if (!same) continue;
      if (o.host == "127.0.0.1" && s.host != "127.0.0.1") o.host = s.host;  // prefer a LAN address
      dup = true;
      break;
    }
    if (!dup) found.push_back(s);
  }
  ::close(fd);
  return found;
}

static std::string pad(const std::string& s, size_t width) {
  size_t w = displayWidth(s);
  return w >= width ? s + " " : s + std::string(width - w, ' ');
}

void printServers(const std::vector<ServerInfo>& servers, bool color) {
  const char* b = color ? "\033[1m" : "";
  const char* r = color ? "\033[0m" : "";
  if (servers.empty()) {
    std::printf("No schat servers found on the local network.\n");
    return;
  }
  std::printf("%s  #  %s%s%s%sVERSION%s\n", b, pad("NAME", 23).c_str(), pad("ADDRESS", 22).c_str(),
              pad("USERS", 7).c_str(), pad("PASSWORD", 9).c_str(), r);
  int i = 1;
  for (const auto& s : servers) {
    std::string addr = s.host + ":" + std::to_string(s.port);
    std::printf("%3d  %s%s%s%s%s\n", i++, pad(s.name, 23).c_str(), pad(addr, 22).c_str(),
                pad(std::to_string(s.users), 7).c_str(), pad(s.needsPassword ? "yes" : "no", 9).c_str(),
                s.version.c_str());
  }
}

}  // namespace schat
