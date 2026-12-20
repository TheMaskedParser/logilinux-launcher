/*
 * keypad-launcher - Persistent MX Keypad button launcher daemon
 *
 * Uploads icons to MX Keypad LCD buttons and launches URLs or programs when
 * they are pressed. Re-applies icons automatically when the keypad reconnects.
 *
 * Usage:
 *   keypad-launcher [--config PATH]
 *
 * Config format (default ~/.config/logilinux/keypad-launcher.conf):
 *   # comment
 *   <button 0-8> <icon.jpg> url  <url>
 *   <button 0-8> <icon.jpg> exec <program> [args...]
 *
 * Icons should be 118x118 JPEGs. A missing or unreadable icon is not fatal:
 * a warning is logged, the key display is left as-is, and the button still
 * launches its action.
 *
 * `url` opens the URL with xdg-open. `exec` runs the program directly
 * (arguments split on whitespace, no shell). A leading `~` in the icon path or
 * any exec argument is expanded to $HOME.
 */

#include <logilinux/device.h>
#include <logilinux/events.h>
#include <logilinux/logilinux.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <spawn.h>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "../lib/src/devices/mx_keypad_device.h"

extern char **environ;

namespace {

std::atomic<bool> running(true);

void signalHandler(int) { running = false; }

enum class ActionType { URL, EXEC };

struct ButtonEntry {
  int button = -1;
  std::string iconPath;
  ActionType type = ActionType::URL;
  std::vector<std::string> argv; // full command to spawn
  std::vector<uint8_t> jpeg;
};

std::string expandHome(const std::string &path) {
  if (path.empty() || path[0] != '~') {
    return path;
  }
  if (path.size() > 1 && path[1] != '/') {
    return path; // ~user not supported
  }
  const char *home = getenv("HOME");
  return home ? std::string(home) + path.substr(1) : path;
}

std::string defaultConfigPath() {
  const char *xdg = getenv("XDG_CONFIG_HOME");
  std::string base = (xdg && *xdg) ? xdg : expandHome("~/.config");
  return base + "/logilinux/keypad-launcher.conf";
}

std::vector<uint8_t> readJpegFile(const std::string &path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return {};
  }
  std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)),
                            std::istreambuf_iterator<char>());
  if (data.size() < 2 || data[0] != 0xff || data[1] != 0xd8) {
    return {}; // not a JPEG
  }
  return data;
}

bool loadConfig(const std::string &path, std::map<int, ButtonEntry> &entries) {
  std::ifstream file(path);
  if (!file) {
    std::cerr << "Error: cannot open config " << path << std::endl;
    return false;
  }

  std::string line;
  int lineNo = 0;
  bool ok = true;
  while (std::getline(file, line)) {
    lineNo++;
    auto hash = line.find('#');
    if (hash != std::string::npos) {
      line.erase(hash);
    }

    std::istringstream iss(line);
    std::vector<std::string> tokens;
    for (std::string tok; iss >> tok;) {
      tokens.push_back(tok);
    }
    if (tokens.empty()) {
      continue;
    }

    auto fail = [&](const std::string &msg) {
      std::cerr << path << ":" << lineNo << ": " << msg << std::endl;
      ok = false;
    };

    if (tokens.size() < 4) {
      fail("expected: <button> <icon.jpg> url|exec <target...>");
      continue;
    }

    ButtonEntry entry;
    try {
      size_t idx = 0;
      entry.button = std::stoi(tokens[0], &idx);
      if (idx != tokens[0].size()) {
        entry.button = -1;
      }
    } catch (...) {
      entry.button = -1;
    }
    if (entry.button < 0 || entry.button > 8) {
      fail("button must be 0-8, got '" + tokens[0] + "'");
      continue;
    }

    entry.iconPath = expandHome(tokens[1]);
    entry.jpeg = readJpegFile(entry.iconPath);
    if (entry.jpeg.empty()) {
      // Not fatal: the button still works, it just shows a placeholder.
      std::cerr << path << ":" << lineNo << ": warning: cannot read JPEG icon "
                << entry.iconPath << ", leaving key display unchanged"
                << std::endl;
    }

    if (tokens[2] == "url") {
      if (tokens.size() != 4) {
        fail("url takes exactly one argument");
        continue;
      }
      entry.type = ActionType::URL;
      entry.argv = {"xdg-open", tokens[3]};
    } else if (tokens[2] == "exec") {
      entry.type = ActionType::EXEC;
      for (size_t i = 3; i < tokens.size(); i++) {
        entry.argv.push_back(expandHome(tokens[i]));
      }
    } else {
      fail("action must be 'url' or 'exec', got '" + tokens[2] + "'");
      continue;
    }

    if (entries.count(entry.button)) {
      fail("button " + tokens[0] + " defined more than once");
      continue;
    }
    entries[entry.button] = std::move(entry);
  }

  if (ok && entries.empty()) {
    std::cerr << "Error: no buttons configured in " << path << std::endl;
    return false;
  }
  return ok;
}

void launch(const ButtonEntry &entry) {
  std::vector<char *> argv;
  for (const auto &arg : entry.argv) {
    argv.push_back(const_cast<char *>(arg.c_str()));
  }
  argv.push_back(nullptr);

  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  // Detach launched programs into their own session so they outlive us.
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);

  pid_t pid;
  int err = posix_spawnp(&pid, argv[0], nullptr, &attr, argv.data(), environ);
  posix_spawnattr_destroy(&attr);

  if (err != 0) {
    std::cerr << "Button " << entry.button << ": failed to launch '"
              << entry.argv[0] << "': " << strerror(err) << std::endl;
  } else {
    std::cout << "Button " << entry.button << ": launched";
    for (const auto &arg : entry.argv) {
      std::cout << " " << arg;
    }
    std::cout << std::endl;
  }
}

void sleepInterruptible(std::chrono::milliseconds total) {
  auto end = std::chrono::steady_clock::now() + total;
  while (running && std::chrono::steady_clock::now() < end) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

} // namespace

int main(int argc, char *argv[]) {
  std::string configPath = defaultConfigPath();

  for (int i = 1; i < argc; i++) {
    std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      std::cout << "Usage: " << argv[0] << " [--config PATH]\n\n"
                << "Default config: " << defaultConfigPath() << "\n\n"
                << "Config lines:\n"
                << "  <button 0-8> <icon.jpg> url  <url>\n"
                << "  <button 0-8> <icon.jpg> exec <program> [args...]\n";
      return 0;
    } else if (arg == "--config" && i + 1 < argc) {
      configPath = argv[++i];
    } else {
      std::cerr << "Error: unknown argument " << arg << std::endl;
      return 1;
    }
  }

  std::map<int, ButtonEntry> entries;
  if (!loadConfig(configPath, entries)) {
    return 1;
  }
  std::cout << "Loaded " << entries.size() << " button(s) from " << configPath
            << std::endl;

  signal(SIGINT, signalHandler);
  signal(SIGTERM, signalHandler);
  signal(SIGCHLD, SIG_IGN); // auto-reap launched children

  std::mutex launchMutex;
  std::map<int, std::chrono::steady_clock::time_point> lastLaunch;
  constexpr auto DEBOUNCE = std::chrono::milliseconds(1000);

  bool reportedMissing = false;

  while (running) {
    LogiLinux::Library lib;
    LogiLinux::DevicePtr devicePtr;
    LogiLinux::MXKeypadDevice *keypad = nullptr;

    for (const auto &dev : lib.discoverDevices()) {
      if (dev->getType() != LogiLinux::DeviceType::MX_KEYPAD) {
        continue;
      }
      auto *kp = dynamic_cast<LogiLinux::MXKeypadDevice *>(dev.get());
      if (kp && kp->hasCapability(LogiLinux::DeviceCapability::LCD_DISPLAY)) {
        devicePtr = dev;
        keypad = kp;
        break;
      }
    }

    if (!keypad) {
      if (!reportedMissing) {
        std::cout << "Waiting for MX Keypad..." << std::endl;
        reportedMissing = true;
      }
      sleepInterruptible(std::chrono::seconds(2));
      continue;
    }

    if (!keypad->initialize()) {
      std::cerr << "Failed to initialize MX Keypad at "
                << keypad->getInfo().device_path
                << " (check hidraw permissions / udev rule)" << std::endl;
      reportedMissing = false;
      sleepInterruptible(std::chrono::seconds(5));
      continue;
    }

    reportedMissing = false;
    std::cout << "Connected: " << keypad->getInfo().name << " ("
              << keypad->getInfo().device_path << ")" << std::endl;

    for (const auto &[button, entry] : entries) {
      if (entry.jpeg.empty()) {
        continue; // no icon; leave the key's display as-is
      }
      if (!keypad->setKeyImage(button, entry.jpeg)) {
        std::cerr << "Failed to set icon on button " << button << std::endl;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    keypad->setEventCallback([&](LogiLinux::EventPtr event) {
      auto button = std::dynamic_pointer_cast<LogiLinux::ButtonEvent>(event);
      if (!button || !button->pressed) {
        return;
      }
      auto it = entries.find(button->button_code); // P1/P2 codes never match
      if (it == entries.end()) {
        return;
      }

      std::lock_guard<std::mutex> lock(launchMutex);
      auto now = std::chrono::steady_clock::now();
      auto last = lastLaunch.find(it->first);
      if (last != lastLaunch.end() && now - last->second < DEBOUNCE) {
        return;
      }
      lastLaunch[it->first] = now;
      launch(it->second);
    });

    keypad->startMonitoring();

    while (running && keypad->isMonitoring()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    keypad->stopMonitoring();

    if (running) {
      std::cout << "MX Keypad disconnected, waiting to reconnect..."
                << std::endl;
      sleepInterruptible(std::chrono::seconds(2));
    }
  }

  std::cout << "Exiting." << std::endl;
  return 0;
}
