#ifndef WEB_SERVER_HPP_
#define WEB_SERVER_HPP_

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstring>
#include <thread>

namespace web {

const char* const kResponse =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/html\r\n"
    "Connection: close\r\n\r\n"
    
    "<!doctype html><meta charset=utf-8>"
    "<h1>Hello from the Pi</h1>";

// One connection, start to finish. Browsers open sockets and then sit on them
// without sending anything, so this must not run on the accept loop's thread.
inline void Serve(int client) {
  char request[512];
  ::read(client, request, sizeof(request));  // drain; the answer never changes
  ::write(client, kResponse, std::strlen(kResponse));
  ::close(client);
}

// Blocks forever in accept(), so give it a thread of its own.
inline void Run(int port) {
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);

  const int reuse = 1;
  ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  sockaddr_in addr;
  std::memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port);

  ::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  ::listen(listener, 4);

  while (true) {
    const int client = ::accept(listener, nullptr, nullptr);
    std::thread(Serve, client).detach();
  }
}

}  // namespace web

#endif  // WEB_SERVER_HPP_
