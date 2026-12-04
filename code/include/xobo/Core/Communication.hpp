#pragma once
#include <netinet/in.h>
#include <sys/socket.h>

#include <memory>
#include <string>
#include <system_error>

#include "xobo/Utils/Utils.hpp"

class TCPSocket {
   public:
    TCPSocket();
    ~TCPSocket();

    void setSockopt(int reuse_addr);
    void create_sockaddr(in_port_t port);
    TCPSocket(const TCPSocket &) = delete;
    TCPSocket &operator=(const TCPSocket &) = delete;
    TCPSocket(TCPSocket &&other) noexcept;
    TCPSocket &operator=(TCPSocket &&other) noexcept;

    void connect(const sockaddr_in &addr);

    void bind();
    void listen(int backlog = 10);
    int accept() const;

    template <typename T>
    T receive() {
        T buffer{};
        ssize_t bytes = ::recv(fd_, &buffer, sizeof(T), 0);
        if (bytes <= 0) {
            throw std::system_error(errno, std::system_category(), "Receive failed");
        }
        return buffer;
    }

    template <typename T>
    void send(const T &data) {
        if (::send(fd_, &data, sizeof(T), 0) < 0) {
            throw std::system_error(errno, std::system_category(), "Send failed");
        }
    }

    int descriptor() const noexcept { return fd_; }

    sockaddr_in get_addr() const noexcept { return addr_; }

   private:
    int fd_ = -1;
    sockaddr_in addr_;
};

namespace communication {
TCPSocket create_server_socket(int port, bool reuse_addr = true);
void send_string(TCPSocket &sock, const std::string &data);
void *get_library_address(int fd);
void send_data_path(const std::string &path, int server_port = 18000);
}  // namespace communication
