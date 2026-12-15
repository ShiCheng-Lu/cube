#include "net/wifi.hpp"

#include <algorithm>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#endif

#include <cstdlib>

namespace {

/// runs a program (found on PATH) with `args`, no shell in between, and
/// returns its exit status (-1 if it couldn't run) and what it printed
int run(const std::vector<std::string>& args, std::string& output) {
    output.clear();
#if defined(__unix__) || defined(__APPLE__)
    // Everything the child needs is made before forking: between fork and
    // exec it may only make async-signal-safe calls (no allocating)
    std::vector<char*> argv;
    for (const std::string& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    int pipeFds[2];
    if (pipe(pipeFds) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipeFds[0]);
        close(pipeFds[1]);
        return -1;
    }
    if (pid == 0) {
        // The child: stdout and stderr into the pipe, then the program
        dup2(pipeFds[1], STDOUT_FILENO);
        dup2(pipeFds[1], STDERR_FILENO);
        close(pipeFds[0]);
        close(pipeFds[1]);
        execvp(argv[0], argv.data());
        _exit(127);   // not found
    }
    close(pipeFds[1]);
    char buffer[4096];
    for (;;) {
        ssize_t n = read(pipeFds[0], buffer, sizeof(buffer));
        if (n > 0) {
            output.append(buffer, size_t(n));
        } else if (n == 0 || errno != EINTR) {
            break;
        }
    }
    close(pipeFds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#else
    (void)args;
    output = "Wi-Fi setup needs Linux with NetworkManager";
    return -1;
#endif
}

/// nmcli -t's fields: separated by ':', with ':' and '\' inside a field escaped by '\'
std::vector<std::string> splitTerse(const std::string& line) {
    std::vector<std::string> fields(1);
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\' && i + 1 < line.size()) {
            fields.back() += line[++i];
        } else if (line[i] == ':') {
            fields.emplace_back();
        } else {
            fields.back() += line[i];
        }
    }
    return fields;
}

/// the last line nmcli printed, which says what went wrong, without "Error: "
std::string lastLine(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
    size_t newline = text.rfind('\n');
    if (newline != std::string::npos) text = text.substr(newline + 1);
    if (text.rfind("Error: ", 0) == 0) text = text.substr(7);
    return text;
}

} // namespace

Wifi::~Wifi() {
    if (worker_.joinable()) worker_.join();
}

void Wifi::start(std::vector<std::string> args, bool isScan) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (busy_) {
            // Runs after the one running now, unless it's a scan that would
            // push out a connect waiting to run
            if (!pending_ || pending_->isScan || !isScan) pending_ = Command{std::move(args), isScan};
            return;
        }
        busy_ = true;
    }
    if (worker_.joinable()) worker_.join();   // the last one, finished
    worker_ = std::thread([this, command = Command{std::move(args), isScan}]() mutable {
        for (;;) {
            execute(command.args, command.isScan);
            std::lock_guard<std::mutex> lock(mutex_);
            if (!pending_) {
                busy_ = false;
                return;
            }
            command = std::move(*pending_);
            pending_.reset();
        }
    });
}

void Wifi::execute(const std::vector<std::string>& args, bool isScan) {
    {
        std::string output;
        int status = run(args, output);
        // An immediate rescan can be refused; what the radio saw recently will do
        if (isScan && status != 0 && args.back() == "yes") {
            std::vector<std::string> again = args;
            again.back() = "no";
            status = run(again, output);
        }

        std::vector<Network> found;
        if (isScan && status == 0) {
            size_t begin = 0;
            while (begin < output.size()) {
                size_t end = output.find('\n', begin);
                if (end == std::string::npos) end = output.size();
                std::vector<std::string> f = splitTerse(output.substr(begin, end - begin));
                begin = end + 1;
                if (f.size() < 4 || f[1].empty()) continue;   // hidden networks have no name
                Network n;
                n.active = f[0] == "*";
                n.ssid = f[1];
                n.signal = std::atoi(f[2].c_str());
                n.secure = !f[3].empty() && f[3] != "--";
                // One entry per name (several access points can share one)
                auto same = std::find_if(found.begin(), found.end(), [&](const Network& o) { return o.ssid == n.ssid; });
                if (same == found.end()) {
                    found.push_back(n);
                } else {
                    same->signal = std::max(same->signal, n.signal);
                    same->active = same->active || n.active;
                }
            }
            std::sort(found.begin(), found.end(), [](const Network& a, const Network& b) { return a.signal > b.signal; });
        }

        std::lock_guard<std::mutex> lock(mutex_);
        ok_ = status == 0;
        if (status == 127 || status < 0) {
            message_ = "nmcli not found (needs NetworkManager)";
        } else if (isScan) {
            message_ = ok_ ? "" : lastLine(output);
            if (ok_) networks_ = std::move(found);
        } else {
            message_ = ok_ ? "connected" : lastLine(output);
        }
    }
}

void Wifi::scan(bool fresh) {
    start({"nmcli", "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY", "device", "wifi", "list", "--rescan",
           fresh ? "yes" : "no"},
          true);
}

void Wifi::connect(const std::string& ssid, const std::string& password, bool hidden) {
    std::vector<std::string> args{"nmcli", "--wait", "30", "device", "wifi", "connect", ssid};
    if (!password.empty()) {
        args.push_back("password");
        args.push_back(password);
    }
    if (hidden) {
        args.push_back("hidden");
        args.push_back("yes");
    }
    start(std::move(args), false);
}

bool Wifi::busy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return busy_;
}

std::vector<Wifi::Network> Wifi::networks() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return networks_;
}

bool Wifi::ok() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ok_;
}

std::string Wifi::message() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return message_;
}

std::string Wifi::activeSsid() const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const Network& n : networks_) {
        if (n.active) return n.ssid;
    }
    return "";
}
