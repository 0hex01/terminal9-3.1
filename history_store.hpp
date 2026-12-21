#pragma once

#include "history_crypto.hpp"
#include <glib.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <signal.h>
#include <unistd.h>
#include <cerrno>
#include <sys/socket.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <sys/random.h>
#include <array>
#include <algorithm>
#include <cctype>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace history_store {
struct Fd {
    int n;
    explicit Fd(int fd) : n(fd) { if (n < 0) throw std::runtime_error("open failed"); }
    ~Fd() { close(n); }
    Fd(const Fd &) = delete;
};
inline void require(bool ok) { if (!ok) throw std::runtime_error("unsafe or unavailable history store"); }
inline void secure_bzero(void *p, size_t n) {
    volatile unsigned char *v = static_cast<volatile unsigned char *>(p);
    while (n--) *v++ = 0;
}
inline void secure_clear(std::string &s) {
    if (!s.empty()) secure_bzero(s.data(), s.size());
    s.clear();
}
inline std::string lower_copy(const std::string &s) {
    std::string out = s;
    for (char &c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
inline bool looks_secret(const std::string &entry) {
    // These patterns reduce common leaks; they cannot identify arbitrary opaque values.
    static const std::regex assignment(
        R"((^|[^A-Za-z0-9_])([A-Za-z0-9_]*(api[_-]?key|api[_-]?token|access[_-]?(key|token)([_-]?id)?|refresh[_-]?token|auth[_-]?(key|token)|client[_-]?secret|secret[_-]?(access[_-]?key|key|token)?|private[_-]?(key|token)|password|passwd|passphrase|authorization|proxy[_-]?authorization|credentials?|cookie|session[_-]?(token|id|key)|csrf[_-]?token|xsrf[_-]?token|personal[_-]?access[_-]?token|token|pat|bearer|jwt)([_-]?(id|base|value|file|path|b64|base64|hash))?["']?\s*[:=]\s*(['"][^'"]+['"]|[^\s,;]+)))",
        std::regex::icase);
    static const std::regex secret_arg(
        R"((--?(password|passwd|passphrase|token|api[_-]?(key|token)|access[_-]?(key|token)([_-]?id)?|secret[_-]?(access[_-]?key|string|key|token)?|refresh[_-]?token|session[_-]?token|auth[_-]?token|client[_-]?secret|authorization|credential|bearer|private[_-]?key|cookie)\s+('[^']+'|"[^"]+"|[^\s;]+)))",
        std::regex::icase);
    static const std::regex password_tool_arg(
        R"(((sshpass\s+-p\s+('[^']+'|"[^"]+"|[^\s;]+))|(mysql|mariadb)\b[^\n;]*\s-p[^\s;]+))",
        std::regex::icase);
    static const std::regex user_password_arg(
        R"(((--user(name)?|-u)\s+[^:\s]+:[^\s;]+))",
        std::regex::icase);
    static const std::regex url_credentials(
        R"(([A-Za-z][A-Za-z0-9+.-]*://[^/\s:@]+:[^/\s@]+@))",
        std::regex::icase);
    static const std::regex auth_header(
        R"(((proxy-)?authorization\s*:\s*(bearer|basic)\s+[A-Za-z0-9._~+/-]+))",
        std::regex::icase);
    static const std::regex known_token(
        R"((\b(gh[pousr]_[A-Za-z0-9]{12,}|github_pat_[A-Za-z0-9_]{12,}|glpat-[A-Za-z0-9_-]{12,}|xox[baprs]-[A-Za-z0-9-]{8,}|AKIA[0-9A-Z]{16}|AIza[A-Za-z0-9_-]{30,}|ya29\.[A-Za-z0-9_-]{20,}|(sk|rk)_(live|test)_[A-Za-z0-9]{12,}|sk-[A-Za-z0-9-]{24,}|eyJ[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,})\b))",
        std::regex::icase);
    std::string lower = lower_copy(entry);
    if (lower.find("-----begin ") != std::string::npos &&
        (lower.find(" private key-----") != std::string::npos ||
         lower.find(" private key block-----") != std::string::npos))
        return true;
    return std::regex_search(entry, assignment) ||
           std::regex_search(entry, secret_arg) ||
           std::regex_search(entry, password_tool_arg) ||
           std::regex_search(entry, user_password_arg) ||
           std::regex_search(entry, url_credentials) ||
           std::regex_search(entry, auth_header) ||
           std::regex_search(entry, known_token);
}
inline void write_all(int fd, const std::string &s) {
    for (size_t p = 0; p < s.size();) {
        ssize_t n = write(fd, s.data()+p, s.size()-p);
        if (n < 0 && errno == EINTR) continue;
        require(n > 0); p += n;
    }
}
inline std::string read_all(int fd, size_t limit) {
    std::string s;
    char buf[8192];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        require(n >= 0 && s.size() + n <= limit);
        if (!n) return s;
        s.append(buf, n);
    }
}
inline void check(int fd, bool directory = false) {
    struct stat st{};
    require(fstat(fd, &st) == 0 && st.st_uid == geteuid() && !(st.st_mode & 0077) &&
            (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode) && st.st_nlink == 1));
}
inline void receive(int fd, void *p, size_t n) {
    if (n) require(recv(fd, p, n, MSG_WAITALL) == static_cast<ssize_t>(n));
}
inline void transform(int worker, const std::string &input, std::string &out, bool encrypt) {
    uint32_t size = htonl(input.size());
    write_all(worker, std::string(1, encrypt ? 'E' : 'D') +
              std::string(reinterpret_cast<char*>(&size), sizeof size) + input);
    receive(worker, &size, sizeof size);
    size = ntohl(size);
    require(size <= 16 * 1024 * 1024 + 32);
    out.resize(size);
    receive(worker, out.data(), size);
}
inline int update(int worker, bool append, const std::string &entry, bool *blocked = nullptr) {
    constexpr size_t limit = 16 * 1024 * 1024;
    std::string ciphertext, history;
    auto wipe = [&]() {
        secure_clear(ciphertext);
        secure_clear(history);
    };
    if (blocked) *blocked = false;
    if (append && looks_secret(entry)) {
        if (blocked) *blocked = true;
        return 0;
    }
    try {
        g_autofree char *path = g_build_filename(g_get_user_state_dir(), "terminal9", nullptr);
        require(g_mkdir_with_parents(path, 0700) == 0);
        Fd dir(open(path, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY));
        check(dir.n, true);
        const int safe = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
        Fd lock(openat(dir.n, "history.lock", safe | O_RDWR | O_CREAT, 0600));
        check(lock.n); require(flock(lock.n, LOCK_EX) == 0);
        int vault = openat(dir.n, "history.enc", safe | O_RDONLY);
        require(vault >= 0 || errno == ENOENT);
        if (vault >= 0) {
            Fd f(vault); check(f.n); ciphertext = read_all(f.n, limit + 32);
        } else if (!append) { wipe(); return 0; }
        if (vault >= 0) {
            transform(worker, ciphertext, history, false);
            require(!history.empty() && history.back() == '\0');
        }
        if (!append) { write_all(STDOUT_FILENO, history); wipe(); return 0; }
        history += entry;
        history.push_back('\0');
        if (history.size() > limit)
            history.erase(0, history.find('\0', history.size()-limit) + 1);
        transform(worker, history, ciphertext, true);
        g_autofree gchar *tmp = g_build_filename(path, "history.tmp.XXXXXX", nullptr);
        Fd out(g_mkstemp_full(tmp, O_WRONLY | O_CLOEXEC, 0600));
        try {
            write_all(out.n, ciphertext);
            require(fsync(out.n) == 0 && renameat(AT_FDCWD, tmp, dir.n, "history.enc") == 0);
            require(fsync(dir.n) == 0);
        } catch (...) { unlink(tmp); throw; }
        wipe();
        return 0;
    } catch (const std::exception &) {
        wipe();
        fputs("Terminal9: encrypted history unavailable; not falling back to plaintext.\n", stderr);
        return 1;
    }
}

inline std::string read_history_locked(int worker, int dir)
{
    constexpr size_t limit = 16 * 1024 * 1024;
    std::string ciphertext, history;
    try {
        const int safe = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
        int vault = openat(dir, "history.enc", safe | O_RDONLY);
        require(vault >= 0 || errno == ENOENT);
        if (vault >= 0) {
            Fd file(vault);
            check(file.n);
            ciphertext = read_all(file.n, limit + 32);
            transform(worker, ciphertext, history, false);
            require(history.size() <= limit &&
                    (history.empty() || history.back() == '\0'));
        }
        secure_clear(ciphertext);
        return history;
    } catch (...) {
        secure_clear(ciphertext);
        secure_clear(history);
        throw;
    }
}

inline std::vector<std::string> history_entries(const std::string &history)
{
    std::vector<std::string> entries;
    size_t pos = 0;
    while (pos < history.size()) {
        size_t end = history.find('\0', pos);
        require(end != std::string::npos && end > pos);
        entries.emplace_back(history, pos, end - pos);
        pos = end + 1;
    }
    return entries;
}

inline std::string load_history(int worker)
{
    g_autofree char *path = g_build_filename(g_get_user_state_dir(), "terminal9", nullptr);
    require(g_mkdir_with_parents(path, 0700) == 0);
    Fd dir(open(path, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY));
    check(dir.n, true);
    const int safe = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    Fd lock(openat(dir.n, "history.lock", safe | O_RDWR | O_CREAT, 0600));
    check(lock.n);
    require(flock(lock.n, LOCK_EX) == 0);
    return read_history_locked(worker, dir.n);
}

// Apply deletions to the latest vault only if the user's snapshot is still a
// prefix. Concurrently appended commands are preserved; unexpected rewrites
// or history-window truncation abort instead of deleting the wrong entries.
inline int delete_history_entries(int worker,
                                  const std::vector<std::string> &snapshot,
                                  const std::set<size_t> &removed)
{
    constexpr size_t limit = 16 * 1024 * 1024;
    if (removed.empty()) return 0;
    for (size_t index : removed)
        require(index < snapshot.size());
    g_autofree char *path = g_build_filename(g_get_user_state_dir(), "terminal9", nullptr);
    require(g_mkdir_with_parents(path, 0700) == 0);
    Fd dir(open(path, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY));
    check(dir.n, true);
    const int safe = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    Fd lock(openat(dir.n, "history.lock", safe | O_RDWR | O_CREAT, 0600));
    check(lock.n);
    require(flock(lock.n, LOCK_EX) == 0);

    std::string current;
    std::vector<std::string> entries;
    std::string plaintext, ciphertext;
    auto wipe = [&]() {
        secure_clear(current);
        secure_clear(plaintext);
        secure_clear(ciphertext);
        for (auto &entry : entries) secure_clear(entry);
    };
    try {
        current = read_history_locked(worker, dir.n);
        entries = history_entries(current);
        if (entries.size() < snapshot.size() ||
            !std::equal(snapshot.begin(), snapshot.end(), entries.begin())) {
            wipe();
            return 1;
        }
        for (size_t i = 0; i < entries.size(); ++i)
            if (!removed.count(i)) {
                plaintext += entries[i];
                plaintext.push_back('\0');
            }
        require(plaintext.size() <= limit);
        if (plaintext.empty()) {
            if (unlinkat(dir.n, "history.enc", 0) != 0 && errno != ENOENT)
                throw std::runtime_error("history unlink failed");
            require(fsync(dir.n) == 0);
            wipe();
            return 0;
        }
        transform(worker, plaintext, ciphertext, true);
        g_autofree gchar *tmp = g_build_filename(path, "history.tmp.XXXXXX", nullptr);
        Fd out(g_mkstemp_full(tmp, O_WRONLY | O_CLOEXEC, 0600));
        try {
            write_all(out.n, ciphertext);
            require(fsync(out.n) == 0 &&
                    renameat(AT_FDCWD, tmp, dir.n, "history.enc") == 0);
            require(fsync(dir.n) == 0);
        } catch (...) {
            unlink(tmp);
            throw;
        }
        wipe();
        return 0;
    } catch (...) {
        wipe();
        throw;
    }
}

// Replace the vault only when it still matches the exact snapshot shown to
// the user. This supports importing legacy history without losing concurrent
// updates from another pane.
inline int replace_history_entries(int worker,
                                   const std::vector<std::string> &snapshot,
                                   const std::vector<std::string> &replacement,
                                   size_t &filtered)
{
    constexpr size_t limit = 16 * 1024 * 1024;
    filtered = 0;
    g_autofree char *path = g_build_filename(g_get_user_state_dir(), "terminal9", nullptr);
    require(g_mkdir_with_parents(path, 0700) == 0);
    Fd dir(open(path, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY));
    check(dir.n, true);
    const int safe = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    Fd lock(openat(dir.n, "history.lock", safe | O_RDWR | O_CREAT, 0600));
    check(lock.n);
    require(flock(lock.n, LOCK_EX) == 0);

    std::string current, plaintext, ciphertext;
    std::vector<std::string> entries;
    auto wipe = [&]() {
        secure_clear(current);
        secure_clear(plaintext);
        secure_clear(ciphertext);
        for (auto &entry : entries) secure_clear(entry);
    };
    try {
        current = read_history_locked(worker, dir.n);
        entries = history_entries(current);
        if (entries != snapshot) {
            wipe();
            return 1;
        }
        for (const auto &entry : replacement) {
            if (looks_secret(entry)) {
                ++filtered;
                continue;
            }
            require(!entry.empty() && entry.find('\0') == std::string::npos);
            require(plaintext.size() + entry.size() + 1 <= limit);
            plaintext += entry;
            plaintext.push_back('\0');
        }
        if (plaintext.empty()) {
            if (unlinkat(dir.n, "history.enc", 0) != 0 && errno != ENOENT)
                throw std::runtime_error("history unlink failed");
            require(fsync(dir.n) == 0);
            wipe();
            return 0;
        }
        transform(worker, plaintext, ciphertext, true);
        g_autofree gchar *tmp = g_build_filename(path, "history.tmp.XXXXXX", nullptr);
        Fd out(g_mkstemp_full(tmp, O_WRONLY | O_CLOEXEC, 0600));
        try {
            write_all(out.n, ciphertext);
            require(fsync(out.n) == 0 &&
                    renameat(AT_FDCWD, tmp, dir.n, "history.enc") == 0);
            require(fsync(dir.n) == 0);
        } catch (...) {
            unlink(tmp);
            throw;
        }
        wipe();
        return 0;
    } catch (...) {
        wipe();
        throw;
    }
}

// Files stay user-owned; the authenticated root worker performs only crypto.
inline int session(bool manage = false) {
    try {
        // The coprocess shares the pane's foreground process group, so tty
        // signals (Ctrl+C, Ctrl+\) would otherwise kill it and silently stop
        // history saving. It exits on stdin EOF / parent death instead.
        signal(SIGINT, SIG_IGN);
        signal(SIGQUIT, SIG_IGN);
        require(prctl(PR_SET_DUMPABLE, 0) == 0 && prctl(PR_SET_PDEATHSIG, SIGTERM) == 0);
        std::array<unsigned char, 16> random{};
        require(getrandom(random.data(), random.size(), 0) == static_cast<ssize_t>(random.size()));
        std::array<char, 33> token{};
        for (unsigned i=0; i<random.size(); ++i) snprintf(token.data()+2*i, 3, "%02x", random[i]);
        Fd listener(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
        sockaddr_un addr{}; addr.sun_family = AF_UNIX;
        int len = snprintf(addr.sun_path+1, sizeof(addr.sun_path)-1, "terminal9-history-%s", token.data());
        require(bind(listener.n, reinterpret_cast<sockaddr*>(&addr),
                     offsetof(sockaddr_un, sun_path)+1+len)==0 && listen(listener.n, 1)==0);
        write_all(STDOUT_FILENO, std::string(token.data())+"\n");
        secure_bzero(random.data(), random.size());
        secure_bzero(token.data(), token.size());
        // Bash signals successful authentication; cancellation closes stdin.
        require(getchar() == '!');
        Fd worker(accept4(listener.n, nullptr, nullptr, SOCK_CLOEXEC));
        ucred peer{}; socklen_t n=sizeof peer;
        require(getsockopt(worker.n,SOL_SOCKET,SO_PEERCRED,&peer,&n)==0 && peer.uid==0);
        if (manage) {
            std::string history = load_history(worker.n);
            auto entries = history_entries(history);
            write_all(STDOUT_FILENO, std::to_string(entries.size()) + "\n");
            for (const auto &entry : entries)
                write_all(STDOUT_FILENO, entry + std::string(1, '\0'));
            secure_clear(history);

            int action = getchar();
            if (action == 'Q') {
                for (auto &entry : entries) secure_clear(entry);
                return 0;
            }
            if (action != 'D' && action != 'R') {
                for (auto &entry : entries) secure_clear(entry);
                return 1;
            }
            if (action == 'R') {
                std::string count_text;
                for (int c; (c = getchar()) != EOF && c != '\n';) {
                    require(count_text.size() < 16);
                    count_text.push_back(static_cast<char>(c));
                }
                require(!count_text.empty() &&
                        std::all_of(count_text.begin(), count_text.end(), [](unsigned char c) {
                            return std::isdigit(c);
                        }));
                size_t used = 0;
                size_t count = std::stoull(count_text, &used);
                require(used == count_text.size() && count <= 100000);
                std::vector<std::string> replacement;
                replacement.reserve(count);
                size_t total = 0;
                for (size_t i = 0; i < count; ++i) {
                    std::string entry;
                    bool terminated = false;
                    for (int c; (c = getchar()) != EOF;) {
                        if (c == '\0') {
                            terminated = true;
                            break;
                        }
                        require(entry.size() < 1024 * 1024);
                        entry.push_back(static_cast<char>(c));
                    }
                    require(terminated && !entry.empty());
                    total += entry.size() + 1;
                    require(total <= 16 * 1024 * 1024);
                    replacement.emplace_back(std::move(entry));
                }
                size_t filtered = 0;
                int result = replace_history_entries(worker.n, entries, replacement, filtered);
                for (auto &entry : entries) secure_clear(entry);
                for (auto &entry : replacement) secure_clear(entry);
                if (result == 0) {
                    write_all(STDOUT_FILENO, "OK " + std::to_string(filtered) + "\n");
                    return 0;
                }
                write_all(STDOUT_FILENO, "CHANGED\n");
                return 2;
            }
            std::string indices_text;
            for (int c; (c = getchar()) != EOF && c != '\n';) {
                require(indices_text.size() < 1024 * 1024);
                indices_text.push_back(static_cast<char>(c));
            }
            std::set<size_t> removed;
            std::istringstream input(indices_text);
            std::string item;
            while (std::getline(input, item, ',')) {
                require(!item.empty() &&
                        std::all_of(item.begin(), item.end(), [](unsigned char c) {
                            return std::isdigit(c);
                        }));
                size_t used = 0;
                auto index = std::stoull(item, &used);
                require(used == item.size() && removed.insert(index).second);
            }
            int result = delete_history_entries(worker.n, entries, removed);
            for (auto &entry : entries) secure_clear(entry);
            if (result == 0) {
                write_all(STDOUT_FILENO, "OK\n");
                return 0;
            }
            write_all(STDOUT_FILENO,
                      "CHANGED\n");
            return 2;
        }
        if (update(worker.n, false, {})) return 1;
        write_all(STDOUT_FILENO, std::string(1, '\0')); // end of initial entries
        std::string entry;
        for (int c; (c = getchar()) != EOF;) {
            if (c) {
                require(entry.size() < 1024 * 1024);
                entry.push_back(static_cast<char>(c));
            } else {
                bool blocked = false;
                if (!entry.empty() && update(worker.n, true, entry, &blocked)) return 1;
                if (blocked) {
                    fputs("Terminal9: command looked like a secret and was not saved to encrypted history.\n", stderr);
                    write_all(STDOUT_FILENO, std::string("S\0", 2));
                } else {
                    write_all(STDOUT_FILENO, std::string(1, '\0')); // committed
                }
                secure_clear(entry);
            }
        }
        secure_clear(entry);
        return 0;
    } catch (const std::exception &) {
        fputs("Terminal9: history remains locked.\n", stderr);
        return 1;
    }
}
}
