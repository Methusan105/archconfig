#pragma once
// Windows shims so the installer and the packer build from the same sources as on
// Linux. The Linux code speaks POSIX - fork/exec for children, signals, pipes, and
// sockets treated as file descriptors - and this header supplies exactly those.

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <process.h>
#include <shellapi.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>


namespace win {

// ------------------------------------------------------------------ sockets ---

inline std::set<SOCKET>& sockets() {
    static std::set<SOCKET> set;
    return set;
}

inline void net_init() {
    static bool once = false;
    if (once) return;
    WSADATA data {};
    WSAStartup(MAKEWORD(2, 2), &data);
    once = true;
}

inline bool tracked(int fd) {
    return sockets().find(static_cast<SOCKET>(static_cast<unsigned long long>(fd))) !=
           sockets().end();
}

inline int fd_read(int fd, void* buffer, size_t size) {
    if (tracked(fd)) {
        const int got = recv(static_cast<SOCKET>(static_cast<unsigned long long>(fd)),
                             static_cast<char*>(buffer), static_cast<int>(size), 0);
        return got < 0 ? -1 : got;
    }
    return _read(fd, buffer, static_cast<unsigned>(size));
}

inline int fd_write(int fd, const void* buffer, size_t size) {
    if (tracked(fd)) {
        return send(static_cast<SOCKET>(static_cast<unsigned long long>(fd)),
                    static_cast<const char*>(buffer), static_cast<int>(size), 0);
    }
    return _write(fd, buffer, static_cast<unsigned>(size));
}

inline int fd_close(int fd) {
    if (tracked(fd)) {
        sockets().erase(static_cast<SOCKET>(static_cast<unsigned long long>(fd)));
        return closesocket(static_cast<SOCKET>(static_cast<unsigned long long>(fd)));
    }
    return _close(fd);
}

inline int fd_socket(int family, int type, int protocol) {
    net_init();
    const SOCKET s = socket(family, type, protocol);
    if (s == INVALID_SOCKET) return -1;
    sockets().insert(s);
    return static_cast<int>(s);
}

inline int fd_accept(int listener, void* address, int* length) {
    const SOCKET s = accept(static_cast<SOCKET>(static_cast<unsigned long long>(listener)),
                            static_cast<sockaddr*>(address), length);
    if (s == INVALID_SOCKET) return -1;
    sockets().insert(s);
    return static_cast<int>(s);
}

inline int fd_bind_listen(int fd, int port) {
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<unsigned short>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int one = 1;
    setsockopt(static_cast<SOCKET>(static_cast<unsigned long long>(fd)), SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&one), sizeof one);
    return bind(static_cast<SOCKET>(static_cast<unsigned long long>(fd)),
                reinterpret_cast<sockaddr*>(&address), sizeof address);
}

inline int fd_listen(int fd, int backlog) {
    return listen(static_cast<SOCKET>(static_cast<unsigned long long>(fd)), backlog);
}

// ------------------------------------------------------------------ children ---
//
// fork() + execlp() becomes CreateProcess(). A child that wants a live stdin (tar
// reading the stream) gets one end of a pipe; the caller writes to the other.

struct Child {
    PROCESS_INFORMATION info {};
    HANDLE stdin_write = INVALID_HANDLE_VALUE;
    bool started = false;
};

inline std::string quote(const std::string& argument) {
    if (argument.find_first_of(" \t\"") == std::string::npos) return argument;
    std::string out = "\"";
    for (char c : argument) {
        if (c == '"') out += "\\\"";
        else out += c;
    }
    out += "\"";
    return out;
}

inline bool spawn(Child& child, const std::string& executable,
                  const std::vector<std::string>& arguments, bool feed_stdin) {
    std::string command = quote(executable);
    for (const auto& argument : arguments) command += " " + quote(argument);

    SECURITY_ATTRIBUTES security {};
    security.nLength = sizeof security;
    security.bInheritHandle = TRUE;

    HANDLE read_end = INVALID_HANDLE_VALUE;
    HANDLE write_end = INVALID_HANDLE_VALUE;
    if (feed_stdin) {
        if (!CreatePipe(&read_end, &write_end, &security, 1 << 20)) return false;
        SetHandleInformation(write_end, HANDLE_FLAG_INHERIT, 0);
    }

    STARTUPINFOA startup {};
    startup.cb = sizeof startup;
    if (feed_stdin) {
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = read_end;
        startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    }

    std::vector<char> buffer(command.begin(), command.end());
    buffer.push_back('\0');
    const BOOL ok = CreateProcessA(nullptr, buffer.data(), nullptr, nullptr, feed_stdin,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child.info);
    if (read_end != INVALID_HANDLE_VALUE) CloseHandle(read_end);
    if (!ok) {
        if (write_end != INVALID_HANDLE_VALUE) CloseHandle(write_end);
        return false;
    }
    child.stdin_write = write_end;
    child.started = true;
    return true;
}

inline int stdin_fd(const Child& child) {
    return child.stdin_write == INVALID_HANDLE_VALUE
               ? -1
               : _open_osfhandle(reinterpret_cast<intptr_t>(child.stdin_write), _O_BINARY);
}

inline int wait_for(Child& child) {
    if (!child.started) return -1;
    WaitForSingleObject(child.info.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(child.info.hProcess, &code);
    CloseHandle(child.info.hProcess);
    CloseHandle(child.info.hThread);
    child.started = false;
    return static_cast<int>(code);
}

inline int wait_for_any(Child& child, int* status) {
    if (!child.started) return -1;
    const DWORD result = WaitForSingleObject(child.info.hProcess, 0);
    if (result == WAIT_TIMEOUT) return 0;
    DWORD code = 0;
    GetExitCodeProcess(child.info.hProcess, &code);
    CloseHandle(child.info.hProcess);
    CloseHandle(child.info.hThread);
    child.started = false;
    if (status != nullptr) *status = static_cast<int>(code) << 8;
    return static_cast<int>(child.info.dwProcessId);
}

inline void terminate(int process_id) {
    HANDLE handle = OpenProcess(PROCESS_TERMINATE, FALSE, process_id);
    if (handle == nullptr) return;
    TerminateProcess(handle, 1);
    CloseHandle(handle);
}

// ------------------------------------------------------------------- signals ---

using SignalHandler = void (*)(int);

inline SignalHandler& handler_slot() {
    static SignalHandler handler = nullptr;
    return handler;
}

inline BOOL WINAPI on_console(DWORD type) {
    if ((type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) && handler_slot() != nullptr) {
        handler_slot()(2);
        return TRUE;
    }
    return FALSE;
}

inline SignalHandler set_signal(int which, SignalHandler handler) {
    if (which == 2 || which == 15) {  // SIGINT, SIGTERM
        if (handler != nullptr && handler_slot() == nullptr) {
            SetConsoleCtrlHandler(on_console, TRUE);
        }
        handler_slot() = handler;
        return handler;
    }
    return nullptr;
}

// --------------------------------------------------------------- filesystem ---

inline std::string self_path() {
    char buffer[MAX_PATH] {};
    const DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (length == 0) return "";
    return std::string(buffer, length);
}

}  // namespace win

#endif  // _WIN32
