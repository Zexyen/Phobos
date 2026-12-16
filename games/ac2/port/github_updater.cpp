/*
 * Armored Core 2 (Phobos): Cross-platform GitHub Releases updater.
 *
 * - Windows: WinHTTP + built-in tar.exe (.zip) + safe .old swap + CreateProcessW
 * - Linux (.tar.gz): curl/wget (fork/execvp, no shell) + tar + atomic rename + execv
 * - Linux (.AppImage): curl/wget + chmod 0755 + atomic rename over $APPIMAGE + execv
 *
 * Uses zero external C++ libraries so portable Linux/Windows binaries keep their
 * clean static-runtime / minimal-DT_NEEDED guarantees.
 */

#include "github_updater.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>
#elif !defined(__ANDROID__)
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace ac2::updater {
namespace {

namespace fs = std::filesystem;

std::string ToLowerAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(char(std::tolower(c)));
    return out;
}

std::string Trim(const std::string& s) {
    std::size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    std::size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string StripLeadingV(std::string v) {
    v = Trim(v);
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v.erase(0, 1);
    return v;
}

std::string GithubToken() {
    const char* v = std::getenv("PS2HOST_GITHUB_TOKEN");
    return v ? std::string(v) : std::string();
}

std::string EffectiveCurrentVersion(const Config& cfg) {
    if (const char* override_v = std::getenv("PS2HOST_TEST_VERSION"); override_v && *override_v) {
        return StripLeadingV(override_v);
    }
    return StripLeadingV(cfg.version);
}

std::string UserAgent(const Config& cfg) {
    const std::string target = cfg.target.empty() ? "ac2" : cfg.target;
    const std::string ver = cfg.version.empty() ? "0.0.0" : cfg.version;
    return target + "/" + ver + " (Phobos Affogato Updater)";
}

bool IsHttpsUrl(const std::string& url) {
    return url.rfind("https://", 0) == 0 && url.size() > 8 &&
           url.find_first_of("\r\n\0", 0, 3) == std::string::npos;
}

bool IsGitHubApiUrl(const std::string& url) {
    return url.rfind("https://api.github.com/", 0) == 0;
}

// ------------------------------------------------------------------ Minimal JSON parser

struct Json {
    enum Kind { kNull, kBool, kNumber, kString, kArray, kObject } kind = kNull;
    bool flag = false;
    double number = 0.0;
    std::string text;
    std::vector<Json> items;
    std::vector<std::pair<std::string, Json>> fields;

    const Json& operator[](const char* key) const {
        static const Json none;
        for (const auto& kv : fields) {
            if (kv.first == key) return kv.second;
        }
        return none;
    }
};

struct JsonReader {
    const std::string& s;
    std::size_t at = 0;
    bool ok = true;

    void Space() {
        while (at < s.size() && (s[at] == ' ' || s[at] == '\t' || s[at] == '\n' || s[at] == '\r')) ++at;
    }

    bool Eat(char c) {
        Space();
        if (at < s.size() && s[at] == c) {
            ++at;
            return true;
        }
        return false;
    }

    static void PutUtf8(std::string& out, std::uint32_t c) {
        if (c < 0x80) {
            out += char(c);
        } else if (c < 0x800) {
            out += char(0xC0 | (c >> 6));
            out += char(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += char(0xE0 | (c >> 12));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        } else {
            out += char(0xF0 | (c >> 18));
            out += char(0x80 | ((c >> 12) & 0x3F));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        }
    }

    std::uint32_t Hex4() {
        if (at + 4 > s.size()) {
            ok = false;
            return 0;
        }
        char buf[5] = {s[at], s[at + 1], s[at + 2], s[at + 3], '\0'};
        char* end = nullptr;
        const unsigned long v = std::strtoul(buf, &end, 16);
        if (end != buf + 4) {
            ok = false;
            return 0;
        }
        at += 4;
        return std::uint32_t(v);
    }

    std::string String() {
        std::string out;
        if (!Eat('"')) {
            ok = false;
            return out;
        }
        while (at < s.size() && s[at] != '"') {
            char c = s[at++];
            if (c != '\\') {
                out += c;
                continue;
            }
            if (at >= s.size()) {
                ok = false;
                return out;
            }
            c = s[at++];
            switch (c) {
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    std::uint32_t u = Hex4();
                    if (u >= 0xD800 && u < 0xDC00 && at + 6 <= s.size() && s[at] == '\\' && s[at + 1] == 'u') {
                        at += 2;
                        const std::uint32_t low = Hex4();
                        u = 0x10000u + ((u - 0xD800u) << 10) + (low - 0xDC00u);
                    }
                    PutUtf8(out, u);
                    break;
                }
                default: out += c; break;
            }
        }
        if (at >= s.size()) {
            ok = false;
            return out;
        }
        ++at;
        return out;
    }

    Json Value(int depth = 0) {
        Json v;
        Space();
        if (at >= s.size() || depth > 40) {
            ok = false;
            return v;
        }
        const char c = s[at];
        if (c == '{') {
            ++at;
            v.kind = Json::kObject;
            if (Eat('}')) return v;
            do {
                std::string key = String();
                if (!ok || !Eat(':')) {
                    ok = false;
                    return v;
                }
                v.fields.emplace_back(std::move(key), Value(depth + 1));
            } while (ok && Eat(','));
            if (!Eat('}')) ok = false;
        } else if (c == '[') {
            ++at;
            v.kind = Json::kArray;
            if (Eat(']')) return v;
            do {
                v.items.push_back(Value(depth + 1));
            } while (ok && Eat(','));
            if (!Eat(']')) ok = false;
        } else if (c == '"') {
            v.kind = Json::kString;
            v.text = String();
        } else if (s.compare(at, 4, "true") == 0) {
            v.kind = Json::kBool;
            v.flag = true;
            at += 4;
        } else if (s.compare(at, 5, "false") == 0) {
            v.kind = Json::kBool;
            v.flag = false;
            at += 5;
        } else if (s.compare(at, 4, "null") == 0) {
            at += 4;
        } else {
            char* end = nullptr;
            v.kind = Json::kNumber;
            v.number = std::strtod(s.c_str() + at, &end);
            if (end == s.c_str() + at) {
                ok = false;
                return v;
            }
            at = std::size_t(end - s.c_str());
        }
        return v;
    }
};

// ------------------------------------------------------------------ Version comparison helpers

struct PrereleasePart {
    bool numeric = false;
    std::uint64_t num = 0;
    std::string text;
};

int StageRank(const std::string& s) {
    if (s == "dev") return 0;
    if (s == "alpha" || s == "a") return 1;
    if (s == "beta" || s == "b") return 2;
    if (s == "rc") return 3;
    return 4;
}

std::vector<PrereleasePart> SplitPrerelease(const std::string& pre) {
    std::vector<PrereleasePart> out;
    std::size_t i = 0;
    while (i < pre.size()) {
        if (pre[i] == '.' || pre[i] == '-' || pre[i] == '_') {
            ++i;
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(pre[i]))) {
            std::uint64_t n = 0;
            while (i < pre.size() && std::isdigit(static_cast<unsigned char>(pre[i]))) {
                n = n * 10u + std::uint64_t(pre[i++] - '0');
            }
            PrereleasePart p;
            p.numeric = true;
            p.num = n;
            out.push_back(std::move(p));
        } else {
            std::string word;
            while (i < pre.size() && pre[i] != '.' && pre[i] != '-' && pre[i] != '_' &&
                   !std::isdigit(static_cast<unsigned char>(pre[i]))) {
                word.push_back(char(std::tolower(static_cast<unsigned char>(pre[i++]))));
            }
            if (!word.empty()) {
                PrereleasePart p;
                p.numeric = false;
                p.text = std::move(word);
                out.push_back(std::move(p));
            }
        }
    }
    return out;
}

// ------------------------------------------------------------------ Platform HTTP + Process helpers

#ifdef _WIN32

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(std::size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(std::size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

bool HttpGet(const std::string& url, const std::string& user_agent, int timeout_ms, bool api_json,
             const std::atomic<bool>* cancel, const std::function<void(std::uint64_t)>& on_length,
             const std::function<bool(const char*, std::size_t)>& sink, std::string* why,
             const std::string& token, int hops = 0) {
    if (!IsHttpsUrl(url)) {
        *why = "Refused non-HTTPS URL.";
        return false;
    }
    const std::wstring wide = Widen(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof parts;
    wchar_t host[256] = {}, path[2048] = {}, extra[2048] = {};
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 2048;
    parts.lpszExtraInfo = extra;
    parts.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) {
        *why = "Invalid HTTPS address.";
        return false;
    }
    HINTERNET session = WinHttpOpen(Widen(user_agent).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        *why = "Could not open WinHTTP session (" + std::to_string(GetLastError()) + ").";
        return false;
    }
    WinHttpSetTimeouts(session, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
    bool done = false;
    std::string redirect;
    HINTERNET conn = WinHttpConnect(session, host, parts.nPort, 0);
    HINTERNET req = conn ? WinHttpOpenRequest(conn, L"GET", (std::wstring(path) + extra).c_str(), nullptr,
                                              WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                         : nullptr;
    std::wstring headers = api_json ? L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n"
                                    : L"Accept: application/octet-stream\r\n";
    if (!token.empty() && std::wstring(host) == L"api.github.com") {
        headers += L"Authorization: Bearer " + Widen(token) + L"\r\n";
    }
    if (req) {
        // Always handle redirects manually so we enforce HTTPS-only and never leak tokens cross-host.
        DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never);
    }
    if (!req || !WinHttpSendRequest(req, headers.c_str(), DWORD(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
        *why = "Could not reach " + Narrow(host) + " (" + std::to_string(GetLastError()) + ").";
    } else {
        DWORD status = 0, sz = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        wchar_t loc[4096] = {};
        DWORD loc_sz = sizeof loc;
        if (status >= 301 && status <= 308 &&
            WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, loc, &loc_sz,
                                WINHTTP_NO_HEADER_INDEX)) {
            redirect = Narrow(loc);
        } else if (status != 200) {
            *why = Narrow(host) + " returned HTTP " + std::to_string(status) + ".";
        } else {
            wchar_t len_text[32] = {};
            DWORD len_sz = sizeof len_text;
            const std::uint64_t total =
                WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, len_text,
                                    &len_sz, WINHTTP_NO_HEADER_INDEX)
                    ? std::wcstoull(len_text, nullptr, 10)
                    : 0;
            if (on_length) on_length(total);
            std::vector<char> buf(1u << 16);
            done = true;
            for (;;) {
                if (cancel && cancel->load()) {
                    *why = "Download cancelled.";
                    done = false;
                    break;
                }
                DWORD got = 0;
                if (!WinHttpReadData(req, buf.data(), DWORD(buf.size()), &got)) {
                    *why = "Download interrupted (" + std::to_string(GetLastError()) + ").";
                    done = false;
                    break;
                }
                if (got == 0) break;
                if (!sink(buf.data(), std::size_t(got))) {
                    *why = "Download stopped.";
                    done = false;
                    break;
                }
            }
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    if (!redirect.empty()) {
        if (hops >= 5) {
            *why = "Too many HTTP redirects.";
            return false;
        }
        return HttpGet(redirect, user_agent, timeout_ms, api_json, cancel, on_length, sink, why, token, hops + 1);
    }
    return done;
}

int RunHiddenWin(const std::wstring& cmd, DWORD timeout_ms, std::string* stdout_out = nullptr) {
    HANDLE rd = nullptr, wr = nullptr;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    if (stdout_out && !CreatePipe(&rd, &wr, &sa, 0)) return -1;
    if (rd) SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof si;
    if (wr) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = wr;
        si.hStdError = wr;
    }
    PROCESS_INFORMATION pi{};
    std::wstring line = cmd;
    const BOOL ok = CreateProcessW(nullptr, line.data(), nullptr, nullptr, wr ? TRUE : FALSE, CREATE_NO_WINDOW,
                                   nullptr, nullptr, &si, &pi);
    if (wr) CloseHandle(wr);
    if (!ok) {
        if (rd) CloseHandle(rd);
        return -1;
    }
    CloseHandle(pi.hThread);
    if (rd && stdout_out) {
        char buf[4096];
        DWORD got = 0;
        while (ReadFile(rd, buf, sizeof buf, &got, nullptr) && got > 0) stdout_out->append(buf, got);
        CloseHandle(rd);
    }
    DWORD code = DWORD(-1);
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &code);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hProcess);
    return int(code);
}

#elif !defined(__ANDROID__)

int RunPosixProcess(const std::vector<std::string>& argv, const std::atomic<bool>* cancel,
                    const std::function<bool(const char*, std::size_t)>& on_stdout, std::string* stderr_out) {
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0) return -1;
    if (pipe(err_pipe) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        return -1;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        return -1;
    }
    if (pid == 0) {
        close(out_pipe[0]);
        close(err_pipe[0]);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[1]);
        close(err_pipe[1]);
        const int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        std::vector<char*> args;
        args.reserve(argv.size() + 1);
        for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
        args.push_back(nullptr);
        execvp(args[0], args.data());
        _exit(127);
    }
    close(out_pipe[1]);
    close(err_pipe[1]);
    // Set non-blocking on stderr so we can drain it after stdout closes without deadlock on small error outputs,
    // and set a short read poll on stdout when cancellation is enabled.
    const int err_flags = fcntl(err_pipe[0], F_GETFL, 0);
    if (err_flags >= 0) fcntl(err_pipe[0], F_SETFL, err_flags | O_NONBLOCK);

    std::vector<char> buf(1u << 16);
    bool aborted = false;
    for (;;) {
        if (cancel && cancel->load()) {
            aborted = true;
            break;
        }
        if (cancel) {
            pollfd pfd{};
            pfd.fd = out_pipe[0];
            pfd.events = POLLIN | POLLHUP | POLLERR;
            const int pr = poll(&pfd, 1, 100);
            if (pr == 0) continue;
            if (pr < 0) {
                if (errno == EINTR) continue;
                aborted = true;
                break;
            }
        }
        const ssize_t n = read(out_pipe[0], buf.data(), buf.size());
        if (n > 0) {
            if (on_stdout && !on_stdout(buf.data(), std::size_t(n))) {
                aborted = true;
                break;
            }
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            aborted = true;
            break;
        }
        // Drain any stderr bytes opportunistically so child never blocks on stderr pipe.
        char ebuf[1024];
        for (;;) {
            const ssize_t en = read(err_pipe[0], ebuf, sizeof ebuf);
            if (en > 0) {
                if (stderr_out && stderr_out->size() < 4096) stderr_out->append(ebuf, std::size_t(en));
            } else {
                break;
            }
        }
    }
    if (aborted) {
        kill(pid, SIGTERM);
    }
    close(out_pipe[0]);
    if (err_flags >= 0) fcntl(err_pipe[0], F_SETFL, err_flags);
    char ebuf[1024];
    for (;;) {
        const ssize_t en = read(err_pipe[0], ebuf, sizeof ebuf);
        if (en > 0) {
            if (stderr_out && stderr_out->size() < 4096) stderr_out->append(ebuf, std::size_t(en));
        } else if (en < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    close(err_pipe[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (aborted) return -2;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

bool HttpGet(const std::string& url, const std::string& user_agent, int timeout_ms, bool api_json,
             const std::atomic<bool>* cancel, const std::function<void(std::uint64_t)>&,
             const std::function<bool(const char*, std::size_t)>& sink, std::string* why,
             const std::string& token) {
    if (!IsHttpsUrl(url)) {
        *why = "Refused non-HTTPS URL.";
        return false;
    }
    const int connect_s = std::max(3, (timeout_ms + 999) / 1000);
    std::vector<std::string> curl_cmd = {
        "curl", "-fsSL", "--proto", "=https", "--proto-redir", "=https", "--max-redirs", "5",
        "--connect-timeout", std::to_string(connect_s),
        "-A", user_agent,
        "-H", api_json ? "Accept: application/vnd.github+json" : "Accept: application/octet-stream",
    };
    if (api_json) {
        curl_cmd.push_back("-H");
        curl_cmd.push_back("X-GitHub-Api-Version: 2022-11-28");
        curl_cmd.push_back("--max-time");
        curl_cmd.push_back(std::to_string(std::max(10, connect_s * 2)));
    }
    if (!token.empty() && IsGitHubApiUrl(url)) {
        // curl drops Authorization on cross-host redirects unless --location-trusted is set.
        curl_cmd.push_back("-H");
        curl_cmd.push_back("Authorization: Bearer " + token);
    }
    curl_cmd.push_back(url);

    std::string err_text;
    int code = RunPosixProcess(curl_cmd, cancel, sink, &err_text);
    if (code == 127) {
        // Fallback to wget if curl is not installed.
        err_text.clear();
        std::vector<std::string> wget_cmd = {
            "wget", "-qO-", "--max-redirect=5", "--timeout=" + std::to_string(connect_s),
            "--user-agent=" + user_agent,
            api_json ? "--header=Accept: application/vnd.github+json" : "--header=Accept: application/octet-stream",
        };
        if (api_json) wget_cmd.push_back("--header=X-GitHub-Api-Version: 2022-11-28");
        if (!token.empty() && IsGitHubApiUrl(url)) {
            wget_cmd.push_back("--header=Authorization: Bearer " + token);
        }
        wget_cmd.push_back(url);
        code = RunPosixProcess(wget_cmd, cancel, sink, &err_text);
        if (code == 127) {
            *why = "Neither curl nor wget is installed on this system.";
            return false;
        }
    }
    if (code == 0) return true;
    if (code == -2 || (cancel && cancel->load())) {
        *why = "Download cancelled.";
        return false;
    }
    const std::string detail = Trim(err_text);
    *why = detail.empty() ? ("Download failed (exit " + std::to_string(code) + ").") : detail;
    return false;
}

#endif

}  // namespace

// ------------------------------------------------------------------ StreamingSha256 (FIPS 180-4)

StreamingSha256::StreamingSha256() {
    state_[0] = 0x6a09e667u;
    state_[1] = 0xbb67ae85u;
    state_[2] = 0x3c6ef372u;
    state_[3] = 0xa54ff53au;
    state_[4] = 0x510e527fu;
    state_[5] = 0x9b05688cu;
    state_[6] = 0x1f83d9abu;
    state_[7] = 0x5be0cd19u;
}

void StreamingSha256::Transform(const std::uint8_t block[64]) {
    static constexpr std::uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    auto rotr = [](std::uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); };
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (std::uint32_t(block[i * 4]) << 24) | (std::uint32_t(block[i * 4 + 1]) << 16) |
               (std::uint32_t(block[i * 4 + 2]) << 8) | std::uint32_t(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    std::uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
    for (int i = 0; i < 64; ++i) {
        const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ ((~e) & g);
        const std::uint32_t t1 = h + s1 + ch + kK[i] + w[i];
        const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

void StreamingSha256::Update(const void* data, std::size_t len) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    total_bits_ += std::uint64_t(len) * 8u;
    if (buf_len_ > 0) {
        const std::size_t take = std::min(len, std::size_t(64) - buf_len_);
        std::memcpy(buf_ + buf_len_, p, take);
        buf_len_ += take;
        p += take;
        len -= take;
        if (buf_len_ == 64) {
            Transform(buf_);
            buf_len_ = 0;
        }
    }
    while (len >= 64) {
        Transform(p);
        p += 64;
        len -= 64;
    }
    if (len > 0) {
        std::memcpy(buf_, p, len);
        buf_len_ = len;
    }
}

std::string StreamingSha256::FinalHex() {
    std::uint8_t pad[64] = {};
    pad[0] = 0x80;
    const std::size_t pad_len = (buf_len_ < 56) ? (56 - buf_len_) : (120 - buf_len_);
    const std::uint64_t bits = total_bits_;
    std::uint8_t len_be[8];
    for (int i = 0; i < 8; ++i) len_be[i] = std::uint8_t((bits >> (56 - 8 * i)) & 0xFFu);

    std::size_t rem = pad_len;
    bool first = true;
    while (rem > 0) {
        const std::size_t n = std::min(rem, std::size_t(64));
        if (first) {
            Update(pad, n);
            first = false;
        } else {
            std::uint8_t zeros[64] = {};
            Update(zeros, n);
        }
        rem -= n;
    }
    Update(len_be, 8);

    std::string hex;
    hex.reserve(64);
    static constexpr char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 8; ++i) {
        for (int shift = 28; shift >= 0; shift -= 4) {
            hex.push_back(kHex[(state_[i] >> shift) & 0xFu]);
        }
    }
    return hex;
}

// ------------------------------------------------------------------ Pure helpers

int CompareVersions(const std::string& a_in, const std::string& b_in) {
    auto split = [](const std::string& raw, std::vector<std::uint64_t>* nums, std::string* pre) {
        std::string s = StripLeadingV(raw);
        const std::size_t plus = s.find('+');
        if (plus != std::string::npos) s.resize(plus);
        const std::size_t dash = s.find('-');
        std::string core = (dash == std::string::npos) ? s : s.substr(0, dash);
        *pre = (dash == std::string::npos) ? "" : s.substr(dash + 1);
        std::size_t i = 0;
        while (i < core.size() && std::isdigit(static_cast<unsigned char>(core[i]))) {
            std::uint64_t n = 0;
            while (i < core.size() && std::isdigit(static_cast<unsigned char>(core[i]))) {
                n = n * 10u + std::uint64_t(core[i++] - '0');
            }
            nums->push_back(n);
            if (i < core.size() && core[i] == '.') ++i;
            else break;
        }
    };
    std::vector<std::uint64_t> na, nb;
    std::string pa, pb;
    split(a_in, &na, &pa);
    split(b_in, &nb, &pb);
    const std::size_t nmax = std::max(na.size(), nb.size());
    for (std::size_t i = 0; i < nmax; ++i) {
        const std::uint64_t x = (i < na.size()) ? na[i] : 0u;
        const std::uint64_t y = (i < nb.size()) ? nb[i] : 0u;
        if (x != y) return x < y ? -1 : 1;
    }
    if (pa.empty() && pb.empty()) return 0;
    if (pa.empty()) return 1;   // stable > pre-release (0.1 > 0.1-beta)
    if (pb.empty()) return -1;

    const auto ta = SplitPrerelease(pa);
    const auto tb = SplitPrerelease(pb);
    const std::size_t tmax = std::min(ta.size(), tb.size());
    for (std::size_t i = 0; i < tmax; ++i) {
        if (ta[i].numeric && tb[i].numeric) {
            if (ta[i].num != tb[i].num) return ta[i].num < tb[i].num ? -1 : 1;
        } else if (ta[i].numeric != tb[i].numeric) {
            return ta[i].numeric ? -1 : 1;
        } else {
            const int ra = StageRank(ta[i].text), rb = StageRank(tb[i].text);
            if (ra != rb) return ra < rb ? -1 : 1;
            if (ta[i].text != tb[i].text) return ta[i].text < tb[i].text ? -1 : 1;
        }
    }
    if (ta.size() != tb.size()) return ta.size() < tb.size() ? -1 : 1;
    return 0;
}

PackageKind DetectPackageKind(const Config& cfg) {
#ifdef _WIN32
    (void)cfg;
    return PackageKind::kWindowsZip;
#elif defined(__linux__) && !defined(__ANDROID__)
    if (!cfg.appimage_path.empty()) return PackageKind::kLinuxAppImage;
    if (const char* env_ai = std::getenv("APPIMAGE"); env_ai && *env_ai) return PackageKind::kLinuxAppImage;
    return PackageKind::kLinuxTarGz;
#else
    (void)cfg;
    return PackageKind::kUnsupported;
#endif
}

std::string ExpectedAssetName(const std::string& release_name, const std::string& version, PackageKind kind) {
    const std::string base = release_name + "-" + StripLeadingV(version);
    switch (kind) {
        case PackageKind::kWindowsZip:    return base + "-windows-x64.zip";
        case PackageKind::kLinuxTarGz:    return base + "-linux-x64.tar.gz";
        case PackageKind::kLinuxAppImage: return base + "-linux-x64.AppImage";
        case PackageKind::kUnsupported:   return "";
    }
    return "";
}

const char* PackageLabel(PackageKind kind) {
    switch (kind) {
        case PackageKind::kWindowsZip:    return "Windows x64 (.zip)";
        case PackageKind::kLinuxTarGz:    return "Linux x64 (.tar.gz)";
        case PackageKind::kLinuxAppImage: return "Linux x64 (.AppImage)";
        case PackageKind::kUnsupported:   return "Unsupported platform";
    }
    return "Unknown";
}

std::string ParseSha256ForFile(const std::string& sums_text, const std::string& filename) {
    std::istringstream in(sums_text);
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.size() < 66) continue;
        std::string hash = ToLowerAscii(line.substr(0, 64));
        bool hex_ok = true;
        for (char c : hash) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                hex_ok = false;
                break;
            }
        }
        if (!hex_ok) continue;
        if (line[64] != ' ' && line[64] != '\t') continue;
        std::string name = Trim(line.substr(65));
        if (!name.empty() && name[0] == '*') name.erase(0, 1);
        if (name.rfind("./", 0) == 0) name.erase(0, 2);
        if (name == filename) return hash;
    }
    return "";
}

bool IsSafeArchiveEntry(const std::string& raw) {
    std::string entry = Trim(raw);
    if (entry.empty()) return true;
    if (entry[0] == '/' || entry[0] == '\\') return false;
    if (entry.size() >= 2 && entry[1] == ':') return false;  // Windows drive prefix
    std::size_t pos = 0;
    while (pos < entry.size()) {
        std::size_t sep = entry.find_first_of("/\\", pos);
        const std::string part = (sep == std::string::npos) ? entry.substr(pos) : entry.substr(pos, sep - pos);
        if (part == "..") return false;
        if (sep == std::string::npos) break;
        pos = sep + 1;
    }
    return true;
}

std::vector<std::string> ExtractReleaseNotesLines(const std::string& notes, std::size_t max_lines) {
    std::vector<std::string> out;
    std::istringstream in(notes);
    std::string line;
    while (out.size() < max_lines && std::getline(in, line)) {
        line = Trim(line);
        if (line.empty()) continue;
        // Clean light markdown syntax for crisp HUD display.
        while (!line.empty() && line[0] == '#') line.erase(0, 1);
        line = Trim(line);
        if (line.empty()) continue;
        if (line.rfind("- ", 0) == 0 || line.rfind("* ", 0) == 0) {
            line = "\xe2\x80\xa2 " + Trim(line.substr(2));
        }
        out.push_back(std::move(line));
    }
    return out;
}

CheckResult SelectReleaseFromJson(const std::string& json_body, const Config& cfg, PackageKind kind) {
    CheckResult res;
    res.current_version = EffectiveCurrentVersion(cfg);
    JsonReader reader{json_body};
    const Json releases = reader.Value();
    if (!reader.ok || releases.kind != Json::kArray) {
        res.error = "GitHub returned an unexpected response.";
        return res;
    }
    res.ok = true;

    bool found_any = false;
    ReleaseInfo best_any;
    bool found_with_asset = false;
    ReleaseInfo best_with_asset;

    for (const Json& r : releases.items) {
        if (r["draft"].flag || r["tag_name"].kind != Json::kString) continue;
        ReleaseInfo info;
        info.tag = r["tag_name"].text;
        info.version = StripLeadingV(info.tag);
        if (info.version.empty()) continue;
        info.title = r["name"].kind == Json::kString ? r["name"].text : info.tag;
        info.page_url = r["html_url"].kind == Json::kString ? r["html_url"].text : "";
        info.published_at = r["published_at"].kind == Json::kString ? r["published_at"].text : "";
        info.notes = r["body"].kind == Json::kString ? r["body"].text : "";
        info.prerelease = r["prerelease"].flag;

        const std::string want_asset = ExpectedAssetName(cfg.release_name, info.version, kind);
        for (const Json& a : r["assets"].items) {
            if (a["name"].kind != Json::kString || a["browser_download_url"].kind != Json::kString) continue;
            const std::string aname = a["name"].text;
            if (aname == "SHA256SUMS.txt") {
                info.checksums_url = a["browser_download_url"].text;
                if (a["url"].kind == Json::kString) info.checksums_api = a["url"].text;
            }
            if (!want_asset.empty() && aname == want_asset) {
                info.asset_name = aname;
                info.download_url = a["browser_download_url"].text;
                if (a["url"].kind == Json::kString) info.asset_api_url = a["url"].text;
                if (a["size"].kind == Json::kNumber && a["size"].number > 0) {
                    info.size = std::uint64_t(a["size"].number);
                }
                if (a["digest"].kind == Json::kString && a["digest"].text.rfind("sha256:", 0) == 0) {
                    info.sha256 = ToLowerAscii(a["digest"].text.substr(7));
                }
            }
        }

        if (!found_any || CompareVersions(info.version, best_any.version) > 0) {
            best_any = info;
            found_any = true;
        }
        if (info.HasAsset() &&
            (!found_with_asset || CompareVersions(info.version, best_with_asset.version) > 0)) {
            best_with_asset = info;
            found_with_asset = true;
        }
    }

    if (found_with_asset &&
        (!found_any || CompareVersions(best_with_asset.version, best_any.version) >= 0)) {
        res.has_any_release = true;
        res.release = std::move(best_with_asset);
    } else if (found_any) {
        res.has_any_release = true;
        res.release = std::move(best_any);
    }

    if (res.has_any_release && CompareVersions(res.release.version, res.current_version) > 0) {
        res.update_available = true;
    }
    return res;
}

// ------------------------------------------------------------------ Installation & OS helpers

bool IsManagedByRecompLauncher() {
    const char* rl = std::getenv("RECOMPLAUNCHER");
    return rl && *rl && std::strcmp(rl, "0") != 0;
}

bool CanInstallInPlace(const Config& cfg, std::string* reason) {
    if (IsManagedByRecompLauncher()) {
        if (reason) *reason = "RecompLauncher keeps this up to date.";
        return false;
    }
    const PackageKind kind = DetectPackageKind(cfg);
    if (kind == PackageKind::kUnsupported) {
        if (reason) *reason = "Automatic install isn't supported on this platform.";
        return false;
    }
#ifdef _WIN32
    if (cfg.exe_dir.empty()) {
        if (reason) *reason = "Install folder is unknown.";
        return false;
    }
    return true;
#elif defined(__linux__) && !defined(__ANDROID__)
    if (kind == PackageKind::kLinuxAppImage) {
        std::string ai = cfg.appimage_path;
        if (ai.empty()) {
            if (const char* env_ai = std::getenv("APPIMAGE"); env_ai && *env_ai) ai = env_ai;
        }
        if (ai.empty()) {
            if (reason) *reason = "AppImage path is unknown.";
            return false;
        }
        const fs::path parent = fs::path(ai).parent_path();
        if (access(parent.c_str(), W_OK) != 0) {
            if (reason) *reason = "The AppImage folder isn't writable (" + parent.string() + ").";
            return false;
        }
        return true;
    }
    if (cfg.exe_dir.empty()) {
        if (reason) *reason = "Install folder is unknown.";
        return false;
    }
    if (access(cfg.exe_dir.c_str(), W_OK) != 0) {
        if (reason) *reason = "The install folder isn't writable (" + cfg.exe_dir + ").";
        return false;
    }
    return true;
#else
    if (reason) *reason = "Automatic install isn't supported on this platform.";
    return false;
#endif
}

void TidyUpdateLeftovers(const Config& cfg) {
    if (IsManagedByRecompLauncher()) return;
    if (cfg.exe_dir.empty()) return;
    std::error_code ec;
    const fs::path folder = fs::u8path(cfg.exe_dir);
    for (const auto& entry : fs::directory_iterator(folder, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() == ".old") {
            std::error_code gone;
            fs::remove(entry.path(), gone);
        }
    }
    fs::remove_all(folder / "update", ec);
    fs::remove_all(folder / ".update-stage", ec);
}

CheckResult CheckForUpdates(const Config& cfg) {
    CheckResult res;
    res.current_version = EffectiveCurrentVersion(cfg);
    if (IsManagedByRecompLauncher()) {
        res.error = "RecompLauncher keeps this up to date.";
        return res;
    }
    if (cfg.github.empty() || cfg.release_name.empty()) {
        res.error = "GitHub repository is not configured.";
        return res;
    }
#if !defined(_WIN32) && !(defined(__linux__) && !defined(__ANDROID__))
    res.error = "GitHub update checks aren't available on this platform.";
    return res;
#else
    const std::string url = "https://api.github.com/repos/" + cfg.github + "/releases?per_page=20";
    std::string body;
    std::string why;
    const bool got = HttpGet(
        url, UserAgent(cfg), 8000, true, nullptr, nullptr,
        [&](const char* d, std::size_t n) {
            body.append(d, n);
            return body.size() < (8u << 20);
        },
        &why, GithubToken());
    if (!got) {
        res.error = why.empty() ? "Could not reach GitHub." : why;
        return res;
    }
    return SelectReleaseFromJson(body, cfg, DetectPackageKind(cfg));
#endif
}

bool OpenUrlWithOs(const std::string& url) {
    if (!IsHttpsUrl(url)) return false;
#ifdef _WIN32
    const HINSTANCE res = ShellExecuteW(nullptr, L"open", Widen(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<std::intptr_t>(res) > 32;
#elif defined(__linux__) && !defined(__ANDROID__)
    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        setsid();
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        execlp("xdg-open", "xdg-open", url.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    return true;
#else
    return false;
#endif
}

namespace {

std::string FetchExpectedSha256(const Config& cfg, const ReleaseInfo& release, const std::atomic<bool>& cancel) {
    if (!release.sha256.empty()) return release.sha256;
    if (release.checksums_url.empty()) return "";
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    const std::string token = GithubToken();
    const std::string url = (!token.empty() && !release.checksums_api.empty()) ? release.checksums_api
                                                                               : release.checksums_url;
    std::string text;
    std::string why;
    const bool ok = HttpGet(
        url, UserAgent(cfg), 10000, false, &cancel, nullptr,
        [&](const char* d, std::size_t n) {
            text.append(d, n);
            return text.size() < (1u << 20);
        },
        &why, token);
    if (!ok) return "";
    return ParseSha256ForFile(text, release.asset_name);
#else
    (void)cfg;
    (void)cancel;
    return "";
#endif
}

#ifdef _WIN32
bool InstallTreeWindows(const fs::path& from, const fs::path& folder, std::string* why) {
    std::error_code ec;
    std::vector<std::pair<fs::path, fs::path>> moved;
    bool ok = true;
    for (const auto& e : fs::recursive_directory_iterator(from, ec)) {
        if (!e.is_regular_file(ec)) continue;
        const fs::path rel = fs::relative(e.path(), from, ec);
        const fs::path dest = folder / rel;
        fs::create_directories(dest.parent_path(), ec);
        std::wstring ext = dest.extension().wstring();
        for (wchar_t& ch : ext) ch = wchar_t(towlower(ch));
        if ((ext == L".exe" || ext == L".dll") && fs::exists(dest, ec)) {
            fs::path old = dest;
            old += L".old";
            DeleteFileW(old.wstring().c_str());
            if (!MoveFileExW(dest.wstring().c_str(), old.wstring().c_str(), MOVEFILE_REPLACE_EXISTING)) {
                *why = "Could not move " + Narrow(dest.filename().wstring()) + " aside (" +
                       std::to_string(GetLastError()) + ").";
                ok = false;
                break;
            }
            moved.emplace_back(dest, old);
        }
        if (!CopyFileW(e.path().wstring().c_str(), dest.wstring().c_str(), FALSE)) {
            *why = "Could not write " + Narrow(dest.filename().wstring()) + " (" +
                   std::to_string(GetLastError()) + ").";
            ok = false;
            break;
        }
    }
    if (ec && ok) {
        *why = "Could not read unpacked update (" + ec.message() + ").";
        ok = false;
    }
    if (!ok) {
        for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
            MoveFileExW(it->second.wstring().c_str(), it->first.wstring().c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }
    return ok;
}
#elif defined(__linux__) && !defined(__ANDROID__)
bool InstallTreePosix(const fs::path& from, const fs::path& folder, std::string* why) {
    std::error_code ec;
    std::vector<std::pair<fs::path, fs::path>> backups;
    std::vector<fs::path> created;
    bool ok = true;

    for (const auto& e : fs::recursive_directory_iterator(from, ec)) {
        if (e.is_symlink(ec)) {
            *why = "Update archive contains an unexpected symlink.";
            ok = false;
            break;
        }
        if (!e.is_regular_file(ec)) continue;
        const fs::path rel = fs::relative(e.path(), from, ec);
        const fs::path dest = folder / rel;
        fs::create_directories(dest.parent_path(), ec);
        const fs::path tmp = dest.string() + ".update.tmp";
        fs::copy_file(e.path(), tmp, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            *why = "Could not stage " + dest.filename().string() + " (" + ec.message() + ").";
            ok = false;
            break;
        }
        struct stat st{};
        if (stat(e.path().c_str(), &st) == 0) {
            chmod(tmp.c_str(), st.st_mode & 0777);
        }
        if (fs::exists(dest, ec)) {
            const fs::path bak = dest.string() + ".update.bak";
            fs::copy_file(dest, bak, fs::copy_options::overwrite_existing, ec);
            if (!ec) backups.emplace_back(dest, bak);
            ec.clear();
        } else {
            created.push_back(dest);
        }
        if (rename(tmp.c_str(), dest.c_str()) != 0) {
            *why = "Could not replace " + dest.filename().string() + " (" + std::strerror(errno) + ").";
            fs::remove(tmp, ec);
            ok = false;
            break;
        }
    }
    if (ec && ok) {
        *why = "Could not read unpacked update (" + ec.message() + ").";
        ok = false;
    }
    if (!ok) {
        for (auto it = backups.rbegin(); it != backups.rend(); ++it) {
            rename(it->second.c_str(), it->first.c_str());
        }
        for (const auto& p : created) {
            std::error_code rem;
            fs::remove(p, rem);
        }
    } else {
        for (const auto& b : backups) {
            std::error_code rem;
            fs::remove(b.second, rem);
        }
    }
    return ok;
}

bool RelaunchPosix(const std::string& exe_path, bool strip_appimage_env) {
    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        setsid();
        if (strip_appimage_env) {
            unsetenv("APPIMAGE");
            unsetenv("APPDIR");
            unsetenv("ARGV0");
            unsetenv("OWD");
        }
        const std::string dir = fs::path(exe_path).parent_path().string();
        if (!dir.empty()) (void)chdir(dir.c_str());
        execl(exe_path.c_str(), exe_path.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    return true;
}
#endif

}  // namespace

InstallResult DownloadAndInstall(const Config& cfg, const ReleaseInfo& release,
                                 const std::atomic<bool>& cancel,
                                 const std::function<void(const Progress&)>& on_progress) {
    InstallResult out;
    auto report = [&](Progress::Phase phase, std::uint64_t dl, std::uint64_t total, const std::string& detail) {
        if (on_progress) on_progress({phase, dl, total, detail});
    };

    if (!release.HasAsset()) {
        out.error = "This release does not include a package for your platform.";
        return out;
    }
    std::string writable_err;
    if (!CanInstallInPlace(cfg, &writable_err)) {
        out.error = writable_err;
        return out;
    }

#if !defined(_WIN32) && !(defined(__linux__) && !defined(__ANDROID__))
    out.error = "Automatic updates aren't supported on this platform.";
    return out;
#else
    const PackageKind kind = DetectPackageKind(cfg);
    const std::string token = GithubToken();
    const std::string dl_url =
        (!token.empty() && !release.asset_api_url.empty()) ? release.asset_api_url : release.download_url;

    std::error_code ec;
    fs::path work;
    fs::path download_path;
    fs::path target_appimage;
    const fs::path exe_dir = fs::u8path(cfg.exe_dir);

    if (kind == PackageKind::kLinuxAppImage) {
        std::string ai = cfg.appimage_path;
        if (ai.empty()) {
            if (const char* env_ai = std::getenv("APPIMAGE"); env_ai && *env_ai) ai = env_ai;
        }
        target_appimage = fs::u8path(ai);
        download_path = target_appimage.parent_path() / ("." + target_appimage.filename().string() + ".update.tmp");
        fs::remove(download_path, ec);
    } else {
        work = exe_dir / (kind == PackageKind::kWindowsZip ? "update" : ".update-stage");
        fs::remove_all(work, ec);
        if (!fs::create_directories(work, ec)) {
            out.error = "Could not create update folder (" + ec.message() + ").";
            return out;
        }
        download_path = work / fs::u8path(release.asset_name);
    }

    auto cleanup = [&]() {
        std::error_code ce;
        if (!work.empty()) fs::remove_all(work, ce);
        if (kind == PackageKind::kLinuxAppImage && !download_path.empty()) fs::remove(download_path, ce);
    };

    report(Progress::Phase::kDownloading, 0, release.size, "Downloading v" + release.version + "...");

#ifdef _WIN32
    std::FILE* f = _wfopen(download_path.wstring().c_str(), L"wb");
#else
    std::FILE* f = std::fopen(download_path.c_str(), "wb");
#endif
    if (!f) {
        cleanup();
        out.error = "Could not write download file.";
        return out;
    }

    StreamingSha256 hasher;
    std::uint64_t total = release.size;
    std::uint64_t got = 0;
    std::string why;
    const bool dl_ok = HttpGet(
        dl_url, UserAgent(cfg), 20000, false, &cancel,
        [&](std::uint64_t len) {
            if (len > 0) total = len;
        },
        [&](const char* data, std::size_t n) {
            if (std::fwrite(data, 1, n, f) != n) {
                why = "Disk write failed while downloading.";
                return false;
            }
            hasher.Update(data, n);
            got += n;
            char msg[128];
            if (total > 0) {
                std::snprintf(msg, sizeof msg, "Downloading v%s... %.1f / %.1f MB",
                              release.version.c_str(), double(got) / 1e6, double(total) / 1e6);
            } else {
                std::snprintf(msg, sizeof msg, "Downloading v%s... %.1f MB",
                              release.version.c_str(), double(got) / 1e6);
            }
            report(Progress::Phase::kDownloading, got, total, msg);
            return !cancel.load();
        },
        &why, token);
    std::fclose(f);

    if (cancel.load()) {
        cleanup();
        out.cancelled = true;
        out.error = "Update download cancelled.";
        return out;
    }
    if (!dl_ok) {
        cleanup();
        out.error = why.empty() ? "Download failed." : why;
        return out;
    }
    if (release.size > 0 && got != release.size) {
        cleanup();
        out.error = "Downloaded size mismatch (" + std::to_string(got) + " of " + std::to_string(release.size) + " bytes).";
        return out;
    }

    report(Progress::Phase::kVerifying, got, total, "Verifying SHA-256 checksum...");
    const std::string actual_sha = hasher.FinalHex();
    const std::string expected_sha = FetchExpectedSha256(cfg, release, cancel);
    if (cancel.load()) {
        cleanup();
        out.cancelled = true;
        out.error = "Update cancelled.";
        return out;
    }
    if (!expected_sha.empty() && actual_sha != expected_sha) {
        cleanup();
        out.error = "SHA-256 checksum mismatch. The download may be corrupted.";
        return out;
    }
    std::fprintf(stderr, "[update] verified %s (%llu bytes, sha256=%s%s)\n",
                 release.asset_name.c_str(), (unsigned long long)got, actual_sha.c_str(),
                 expected_sha.empty() ? ", no digest published" : ", matched");

    if (kind == PackageKind::kLinuxAppImage) {
#if defined(__linux__) && !defined(__ANDROID__)
        report(Progress::Phase::kInstalling, got, total, "Replacing AppImage...");
        if (chmod(download_path.c_str(), 0755) != 0) {
            cleanup();
            out.error = "Could not mark updated AppImage executable.";
            return out;
        }
        if (rename(download_path.c_str(), target_appimage.c_str()) != 0) {
            cleanup();
            out.error = "Could not replace AppImage (" + std::string(std::strerror(errno)) + ").";
            return out;
        }
        report(Progress::Phase::kLaunching, got, total, "Restarting Phobos v" + release.version + "...");
        out.ok = true;
        out.relaunched = RelaunchPosix(target_appimage.string(), /*strip_appimage_env=*/true);
        if (!out.relaunched) {
            out.error = "Installed v" + release.version + ", but could not restart automatically. Launch it again.";
        }
        return out;
#endif
    }

    report(Progress::Phase::kUnpacking, got, total, "Unpacking v" + release.version + "...");
    const fs::path unpacked = work / "new";
    fs::create_directories(unpacked, ec);

#ifdef _WIN32
    wchar_t sysdir[MAX_PATH] = {};
    GetSystemDirectoryW(sysdir, MAX_PATH);
    const fs::path tar = fs::path(sysdir) / L"tar.exe";
    if (!fs::exists(tar, ec)) {
        cleanup();
        out.error = "Windows tar.exe is missing (requires Windows 10 1803 or newer).";
        return out;
    }
    std::string listing;
    if (RunHiddenWin(L"\"" + tar.wstring() + L"\" -tf \"" + download_path.wstring() + L"\"", 60000, &listing) != 0) {
        cleanup();
        out.error = "Could not inspect downloaded zip archive.";
        return out;
    }
    {
        std::istringstream lin(listing);
        std::string entry;
        while (std::getline(lin, entry)) {
            if (!IsSafeArchiveEntry(entry)) {
                cleanup();
                out.error = "Archive contains an unsafe path.";
                return out;
            }
        }
    }
    const int unpack_code = RunHiddenWin(
        L"\"" + tar.wstring() + L"\" -xf \"" + download_path.wstring() + L"\" -C \"" + unpacked.wstring() + L"\"",
        120000);
    if (unpack_code != 0) {
        cleanup();
        out.error = "Could not unpack zip archive (tar exit " + std::to_string(unpack_code) + ").";
        return out;
    }
#elif defined(__linux__) && !defined(__ANDROID__)
    std::string listing;
    std::string tar_err;
    if (RunPosixProcess({"tar", "-tzf", download_path.string()}, nullptr,
                        [&](const char* d, std::size_t n) {
                            listing.append(d, n);
                            return listing.size() < (4u << 20);
                        },
                        &tar_err) != 0) {
        cleanup();
        out.error = "Could not inspect downloaded archive.";
        return out;
    }
    {
        std::istringstream lin(listing);
        std::string entry;
        while (std::getline(lin, entry)) {
            if (!IsSafeArchiveEntry(entry)) {
                cleanup();
                out.error = "Archive contains an unsafe path.";
                return out;
            }
        }
    }
    tar_err.clear();
    const int unpack_code =
        RunPosixProcess({"tar", "-xzf", download_path.string(), "-C", unpacked.string()}, nullptr, nullptr, &tar_err);
    if (unpack_code != 0) {
        cleanup();
        out.error = "Could not unpack archive (tar exit " + std::to_string(unpack_code) + ").";
        return out;
    }
#endif

    // Unwrap single top-level directory (AC2-PC-<version>/) if present.
    fs::path top = unpacked;
    int dirs = 0, files = 0;
    for (const auto& e : fs::directory_iterator(unpacked, ec)) {
        (e.is_directory(ec) ? dirs : files)++;
        top = e.path();
    }
    if (!(dirs == 1 && files == 0)) top = unpacked;

    const std::string bin_name = cfg.target + (kind == PackageKind::kWindowsZip ? ".exe" : "");
    if (!fs::exists(top / fs::u8path(bin_name), ec)) {
        cleanup();
        out.error = "Downloaded archive does not contain " + bin_name + ".";
        return out;
    }

    report(Progress::Phase::kInstalling, got, total, "Installing v" + release.version + "...");
    std::string install_err;
#ifdef _WIN32
    const bool installed = InstallTreeWindows(top, exe_dir, &install_err);
#else
    const bool installed = InstallTreePosix(top, exe_dir, &install_err);
#endif
    if (!installed) {
        cleanup();
        out.error = install_err.empty() ? "Could not install update." : install_err;
        return out;
    }
    cleanup();

    report(Progress::Phase::kLaunching, got, total, "Restarting Phobos v" + release.version + "...");
    const fs::path new_exe = exe_dir / fs::u8path(bin_name);
#ifdef _WIN32
    std::wstring line = L"\"" + new_exe.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, exe_dir.wstring().c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        out.ok = true;
        out.relaunched = true;
    } else {
        out.ok = true;
        out.relaunched = false;
        out.error = "Installed v" + release.version + ", but could not restart automatically. Launch it again.";
    }
#else
    out.ok = true;
    out.relaunched = RelaunchPosix(new_exe.string(), /*strip_appimage_env=*/false);
    if (!out.relaunched) {
        out.error = "Installed v" + release.version + ", but could not restart automatically. Launch it again.";
    }
#endif
    return out;
#endif
}

}  // namespace ac2::updater
