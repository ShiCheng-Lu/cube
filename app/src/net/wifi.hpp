#pragma once

#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

/**
 * @brief Wi-Fi through NetworkManager's command line tool, nmcli (Raspberry Pi
 * OS Bookworm and later): scanning for networks and connecting to one. A
 * network joined is saved by NetworkManager, which rejoins it by itself later.
 *
 * Each command runs on a thread of its own, so the caller (the render loop)
 * never waits: start one, then check busy() and the results each frame.
 * Running nmcli as an ordinary user needs polkit to allow it (see README.md).
 */
class Wifi {
public:
    struct Network {
        std::string ssid;
        int signal = 0;        // 0..100
        bool secure = false;   // needs a password
        bool active = false;   // connected now
    };

    Wifi() = default;
    ~Wifi();
    Wifi(const Wifi&) = delete;
    Wifi& operator=(const Wifi&) = delete;

    /// looks for networks; `fresh` asks the radio to scan again rather than
    /// using what it saw recently. While busy, it runs after the command
    /// running now (one waits at most; a newer one replaces it, but a scan
    /// never replaces a connect).
    void scan(bool fresh = true);
    /// joins `ssid`, with `password` unless it's open (empty); `hidden` for a
    /// network that doesn't announce itself. While busy, as scan().
    void connect(const std::string& ssid, const std::string& password, bool hidden = false);

    bool busy() const;
    /// the last scan's networks, strongest first, one per name
    std::vector<Network> networks() const;
    /// how the last command went: ok, and a message for the user
    bool ok() const;
    std::string message() const;
    /// the network connected now, as the last scan saw it ("" if none)
    std::string activeSsid() const;

private:
    struct Command {
        std::vector<std::string> args;
        bool isScan = false;
    };
    void start(std::vector<std::string> args, bool isScan);
    /// runs one command and keeps its results (on the worker thread)
    void execute(const std::vector<std::string>& args, bool isScan);

    mutable std::mutex mutex_;
    std::thread worker_;
    bool busy_ = false;   // a command is running or waiting
    std::optional<Command> pending_;
    bool ok_ = true;
    std::string message_;
    std::vector<Network> networks_;
};
