#include "xobo/Core/Communication.hpp"
#include "xobo/Utils/Utils.hpp"

#include <arpa/inet.h>
#include <unistd.h>

#include <cstring>
#include <iostream>
#include <stdexcept>

TCPSocket::TCPSocket() {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) {
        throw std::system_error(errno, std::system_category(), "Socket creation failed");
    }
}

TCPSocket::~TCPSocket() {
    if (fd_ >= 0) ::close(fd_);
}

void TCPSocket::setSockopt(int reuse_addr) {
    if (setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &reuse_addr, sizeof(reuse_addr)) < 0) {
        throw std::system_error(errno, std::system_category(), "setsockopt failed");
    }
}

void TCPSocket::create_sockaddr(in_port_t port) {
    struct sockaddr_in addr;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr_ = std::move(addr);
}

void TCPSocket::connect(const sockaddr_in &addr) {
    if (::connect(fd_, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) < 0) {
        throw std::system_error(errno, std::system_category(), "Connect failed");
    }
}

void TCPSocket::bind() {
    if (::bind(fd_, reinterpret_cast<const sockaddr *>(&addr_), sizeof(addr_)) < 0) {
        unsigned short port = ntohs(addr_.sin_port);
        throw std::system_error(errno,
                                std::system_category(),
                                "Bind failed on port " + std::to_string(port));
    }
}

void TCPSocket::listen(int backlog) {
    if (::listen(fd_, backlog) < 0) {
        throw std::system_error(errno, std::system_category(), "Listen failed");
    }
}

int TCPSocket::accept() const {
    socklen_t addr_len = sizeof(addr_);
    int client_fd = ::accept(fd_, (struct sockaddr *)&addr_, &addr_len);

    if (client_fd < 0) {
        throw std::system_error(errno, std::system_category(), "Accept failed");
    }
    XOBO_INFO("connection from " + std::string(inet_ntoa(addr_.sin_addr)));
    return client_fd;
}

TCPSocket::TCPSocket(TCPSocket &&other) noexcept : fd_(other.fd_) { other.fd_ = -1; }

TCPSocket &TCPSocket::operator=(TCPSocket &&other) noexcept {
    if (this != &other) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = other.fd_;
        other.fd_ = -1;
    }
    return *this;
}

namespace communication {

TCPSocket create_server_socket(int port, bool reuse_addr) { return TCPSocket(); }

void send_string(TCPSocket &sock, const std::string &data) {
    char *buf = (char *)malloc(sizeof(char) * (data.size() + 1));  // +1 for null terminator
    strcpy(buf, data.c_str());
    int n = write(sock.descriptor(), buf, data.size());
    if (n <= 0) exit(-1);
    close(sock.descriptor());
    free(buf);
}

void *get_library_address(int fd) {
    struct sockaddr_in clientaddr;
    socklen_t clientaddrlen = sizeof(clientaddr);
    int comm_fd = accept(fd, (struct sockaddr *)&clientaddr, &clientaddrlen);
    const int enable = 1;
    if (setsockopt(comm_fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(int)) < 0) {
        XOBO_ERROR("setsockopt(SO_REUSEADDR) failed");
        exit(-1);
    }

    XOBO_INFO("connection from " + std::string(inet_ntoa(clientaddr.sin_addr)));

    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(comm_fd, &readfds);
    struct timeval timeout;
    timeout.tv_sec = 60;    // wait 60 seconds
    timeout.tv_usec = 0;
    int ready = select(comm_fd + 1, &readfds, NULL, NULL, &timeout);
    if (ready < 0) {
        XOBO_ERROR("select() failed: " + std::string(strerror(errno)));
        close(comm_fd);
        close(fd);
        return nullptr;
    } else if (ready == 0) {
        XOBO_ERROR("timeout: no data received within 3 seconds");
        close(comm_fd);
        close(fd);
        return nullptr;
    }

    char *buf = (char *)malloc(100 * sizeof(char));
    memset(buf, 0, 100 * sizeof(char));
    int n = read(comm_fd, buf, 99);  // Read up to 99 bytes to leave room for null terminator
    if (n <= 0) {
        XOBO_ERROR("error in receiving msg from tracee.");
        free(buf);
        close(comm_fd);
        close(fd);
        return nullptr;
    }
    buf[n] = '\0';  // Ensure null termination
    std::string addr(buf);
    free(buf);

    void *lib_addr = (void *)(xobo::utils::convert_str_2_int(addr));
#ifdef DEBUG_INFO
    XOBO_INFO("the received address is: " + std::to_string(reinterpret_cast<std::uintptr_t>(lib_addr)));
#endif
    close(fd);
    return lib_addr;
}

void send_data_path(const std::string &path, int server_port) {
    const int enable = 1;

    TCPSocket ser = TCPSocket();
    ser.setSockopt(enable);
    ser.create_sockaddr(18080);
    ser.bind();
    ser.listen(10);

    int comm_fd = ser.accept();
    if (setsockopt(comm_fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(int)) < 0) {
        XOBO_ERROR("setsockopt(SO_REUSEADDR) failed");
        exit(-1);
    }

    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        XOBO_ERROR("cannot open socket (" + std::string(strerror(errno)) + ")");
        exit(-1);
    }

    if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(int)) < 0) {
        XOBO_ERROR("setsockopt(SO_REUSEADDR) failed");
        exit(-1);
    }

    struct sockaddr_in servaddr2;
    bzero(&servaddr2, sizeof(servaddr2));
    servaddr2.sin_family = AF_INET;
    servaddr2.sin_port = htons(18000);
    inet_pton(AF_INET, "localhost", &(servaddr2.sin_addr));

    if (connect(sockfd, (struct sockaddr *)&servaddr2, sizeof(servaddr2)) < 0) {
        XOBO_ERROR("connect failed: " + std::string(strerror(errno)));
        exit(-1);
    }

    char *buf = (char *)malloc(sizeof(char) * (path.size() + 1));  // +1 for null terminator
    strcpy(buf, path.c_str());
    int n = write(sockfd, buf, path.size());
    if (n <= 0) {
        free(buf);
        exit(-1);
    }
    close(sockfd);

    close(comm_fd);
    close(ser.descriptor());
    free(buf);
}
}  // namespace communication
