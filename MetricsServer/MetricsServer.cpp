#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>
#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <thread>
#include <chrono>
#include <iomanip>
#include <atomic>
#include <memory>
#include <charconv>
#include <cstdint>
#include <ctime>
#include <algorithm>
#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "Psapi.lib")

using Clock = std::chrono::steady_clock;
constexpr size_t MAX_REQUEST = 512;
constexpr size_t MAX_REPLY = 4096;
constexpr size_t MAX_SESSIONS = 20;
constexpr size_t MAX_REQUEST_IDS = 100000;
constexpr int HELPER_TIMEOUT_MS = 8000;
constexpr DWORD SEND_TIMEOUT_MS = 1000;

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> result;
    size_t start = 0;
    for (;;) {
        size_t end = s.find(';', start);
        result.push_back(s.substr(start, end - start));
        if (end == std::string::npos) return result;
        start = end + 1;
    }
}

template<class T> bool parse_num(const std::string& s, T& n) {
    if (s.empty()) return false;
    for (char c : s) if (c < '0' || c > '9') return false;
    auto result = std::from_chars(s.data(), s.data() + s.size(), n);
    return result.ec == std::errc{} && result.ptr == s.data() + s.size();
}

bool is_valid_client_id(const std::string& cid) {
    if (cid == "A" || cid == "B" || cid == "C") return true;
    for (int n = 1; n <= 10; ++n) if (cid == "L" + std::to_string(n)) return true;
    return false;
}

std::string timestamp() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto t = system_clock::to_time_t(now);
    std::tm tm{};
    localtime_s(&tm, &t);
    std::ostringstream out;
    out << std::put_time(&tm, "%Y-%m-%d %H:%M:%S") << "." << std::setfill('0')
        << std::setw(3) << (duration_cast<milliseconds>(now.time_since_epoch()) % 1000).count();
    return out.str();
}

std::string csv(const std::string& s) {
    if (s.find_first_of(",\"\r\n") == std::string::npos) return s;
    std::string out = "\"";
    for (char c : s) { if (c == '"') out += '"'; out += c; }
    return out + "\"";
}

class Logger {
    std::ofstream file_;
    std::mutex mtx_;
    DWORD pid_ = GetCurrentProcessId();
public:
    Logger() : file_("journal.csv", std::ios::trunc) {
        file_ << "time,pid,role,client_id,id_or_event,operation,result\n";
        file_.flush();
    }
    bool ready() const { return bool(file_); }
    void log(const std::string& cid, const std::string& id, const std::string& op, const std::string& res) {
        std::lock_guard<std::mutex> lock(mtx_);
        file_ << timestamp() << ',' << pid_ << ",SERVER," << csv(cid.empty() ? "-" : cid)
            << ',' << csv(id.empty() ? "-" : id) << ',' << csv(op) << ',' << csv(res) << '\n';
        file_.flush();
        if (!file_) std::cerr << "[SERVER] Journal write failed\n";
    }
};

struct ResourceSnapshot {
    uint64_t cpuTime100ns = 0;
    size_t workingSetKB = 0;
    bool cpuOK = false, ramOK = false;
};
ResourceSnapshot take_resource_snapshot() {
    ResourceSnapshot snap;
    FILETIME created{}, exited{}, kernel{}, user{};
    HANDLE proc = GetCurrentProcess();
    if (GetProcessTimes(proc, &created, &exited, &kernel, &user)) {
        ULARGE_INTEGER k{}, u{};
        k.LowPart = kernel.dwLowDateTime; k.HighPart = kernel.dwHighDateTime;
        u.LowPart = user.dwLowDateTime; u.HighPart = user.dwHighDateTime;
        snap.cpuTime100ns = k.QuadPart + u.QuadPart;
        snap.cpuOK = true;
    }
    else std::cerr << "[SERVER] GetProcessTimes failed: " << GetLastError() << '\n';
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(proc, &pmc, sizeof(pmc))) {
        snap.workingSetKB = pmc.WorkingSetSize / 1024;
        snap.ramOK = true;
    }
    else std::cerr << "[SERVER] GetProcessMemoryInfo failed: " << GetLastError() << '\n';
    return snap;
}

void close_handle(HANDLE& h) {
    if (h != INVALID_HANDLE_VALUE && h != nullptr) {
        if (!CloseHandle(h)) std::cerr << "[SERVER] CloseHandle failed: " << GetLastError() << '\n';
    }
    h = INVALID_HANDLE_VALUE;
}

class HelperProcess {
    HANDLE inWrite_ = INVALID_HANDLE_VALUE, outRead_ = INVALID_HANDLE_VALUE, process_ = INVALID_HANDLE_VALUE;
    std::timed_mutex pipeMtx_;
    bool alive_ = false; // доступ лише під pipeMtx_ або під час start/stop без клієнтів
public:
    ~HelperProcess() { stop(); }
    bool start(const std::wstring& exePath) {
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
        HANDLE inRead = INVALID_HANDLE_VALUE, outWrite = INVALID_HANDLE_VALUE;
        if (!CreatePipe(&inRead, &inWrite_, &sa, 0) ||
            !CreatePipe(&outRead_, &outWrite, &sa, 0) ||
            !SetHandleInformation(inWrite_, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(outRead_, HANDLE_FLAG_INHERIT, 0)) {
            std::cerr << "[SERVER] Pipe setup failed: " << GetLastError() << '\n';
            close_handle(inRead); close_handle(outWrite); close_handle(inWrite_); close_handle(outRead_);
            return false;
        }

        // Діагностика помічника йде у stderr, протокольні відповіді — у stdout.
        HANDLE childErr = INVALID_HANDLE_VALUE;
        HANDLE parentErr = GetStdHandle(STD_ERROR_HANDLE);
        if (parentErr != INVALID_HANDLE_VALUE && parentErr != nullptr) {
            if (!DuplicateHandle(GetCurrentProcess(), parentErr, GetCurrentProcess(), &childErr,
                0, TRUE, DUPLICATE_SAME_ACCESS)) childErr = INVALID_HANDLE_VALUE;
        }
        if (childErr == INVALID_HANDLE_VALUE) {
            childErr = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
        if (childErr == INVALID_HANDLE_VALUE) {
            std::cerr << "[SERVER] Cannot prepare helper stderr\n";
            close_handle(inRead); close_handle(outWrite); close_handle(inWrite_); close_handle(outRead_);
            return false;
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = inRead; si.hStdOutput = outWrite; si.hStdError = childErr;
        PROCESS_INFORMATION pi{};
        std::wstring command = L"\"" + exePath + L"\"";
        BOOL ok = CreateProcessW(exePath.c_str(), command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        DWORD err = ok ? 0 : GetLastError();
        close_handle(inRead); close_handle(outWrite); close_handle(childErr);
        if (!ok) {
            std::cerr << "[SERVER] CreateProcessW failed: " << err << '\n';
            close_handle(inWrite_); close_handle(outRead_);
            return false;
        }
        close_handle(pi.hThread);
        process_ = pi.hProcess;
        alive_ = true;
        std::cout << "[SERVER] Aggregator PID = " << pi.dwProcessId << '\n';
        return true;
    }

    // Один обмін через два pipe одночасно. Дедлайн охоплює також
    // очікування mutex; після втрати відповіді канал більше не використовується.
    bool send_command(const std::string& cmd, std::string& reply) {
        auto deadline = Clock::now() + std::chrono::milliseconds(HELPER_TIMEOUT_MS);
        std::unique_lock<std::timed_mutex> lock(pipeMtx_, std::defer_lock);
        if (!lock.try_lock_until(deadline) || !alive_) return false;
        std::string msg = cmd + "\n";
        if (msg.size() > MAX_REQUEST) return false;
        DWORD total = 0;
        // За протоколом є не більше однієї короткої команди в pipe.
        while (total < msg.size()) {
            DWORD written = 0;
            if (Clock::now() >= deadline ||
                !WriteFile(inWrite_, msg.data() + total, static_cast<DWORD>(msg.size() - total), &written, nullptr)
                || written == 0) {
                alive_ = false; return false;
            }
            total += written;
        }
        reply.clear();
        while (Clock::now() < deadline) {
            DWORD available = 0;
            if (!PeekNamedPipe(outRead_, nullptr, 0, nullptr, &available, nullptr)) {
                alive_ = false; return false;
            }
            if (!available) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            char ch = 0; DWORD got = 0;
            if (!ReadFile(outRead_, &ch, 1, &got, nullptr) || got != 1) { alive_ = false; return false; }
            if (ch == '\n') {
                if (!reply.empty() && reply.back() == '\r') reply.pop_back();
                if (reply.find_first_of("\r\0", 0, 2) != std::string::npos) { alive_ = false; return false; }
                return true;
            }
            reply += ch;
            if (reply.size() >= MAX_REPLY) { alive_ = false; return false; }
        }
        std::cerr << "[SERVER] Aggregator response timeout\n";
        alive_ = false;
        return false;
    }

    // Викликається після завершення всіх потоків клієнтів.
    void stop() {
        close_handle(inWrite_); // EOF для Aggregator
        if (process_ != INVALID_HANDLE_VALUE) {
            DWORD result = WaitForSingleObject(process_, 3000);
            if (result == WAIT_TIMEOUT) {
                std::cerr << "[SERVER] Aggregator did not exit; terminating own helper\n";
                if (TerminateProcess(process_, 1)) {
                    if (WaitForSingleObject(process_, 3000) != WAIT_OBJECT_0)
                        std::cerr << "[SERVER] Helper termination not confirmed\n";
                }
                else std::cerr << "[SERVER] TerminateProcess failed: " << GetLastError() << '\n';
            }
            else if (result != WAIT_OBJECT_0) {
                std::cerr << "[SERVER] WaitForSingleObject failed: " << GetLastError() << '\n';
            }
            close_handle(process_);
        }
        close_handle(outRead_);
        alive_ = false;
    }
};

struct ClientSession {
    explicit ClientSession(SOCKET s) : sock(s) {}
    SOCKET sock;
    std::string clientId, alertSub = "NONE";
    std::unordered_set<uint64_t> requestIds;
    std::mutex sendMtx;
    bool disconnected = false; // під sendMtx
    std::atomic<bool> finished{ false };
};

bool send_all_tcp(SOCKET s, const std::string& msg) {
    size_t off = 0;
    while (off < msg.size()) {
        int n = send(s, msg.data() + off, static_cast<int>(msg.size() - off), 0);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool send_to_client(const std::shared_ptr<ClientSession>& sess, const std::string& line) {
    std::lock_guard<std::mutex> lock(sess->sendMtx);
    if (sess->disconnected || sess->sock == INVALID_SOCKET || line.size() + 1 > MAX_REPLY) return false;
    if (send_all_tcp(sess->sock, line + "\n")) return true;
    sess->disconnected = true;
    shutdown(sess->sock, SD_BOTH);
    return false;
}

void request_disconnect(const std::shared_ptr<ClientSession>& sess) {
    std::lock_guard<std::mutex> lock(sess->sendMtx);
    if (sess->sock != INVALID_SOCKET && !sess->disconnected) {
        sess->disconnected = true;
        shutdown(sess->sock, SD_BOTH);
    }
}

void close_session(const std::shared_ptr<ClientSession>& sess) {
    std::lock_guard<std::mutex> lock(sess->sendMtx);
    if (sess->sock != INVALID_SOCKET) {
        shutdown(sess->sock, SD_BOTH);
        if (closesocket(sess->sock) == SOCKET_ERROR)
            std::cerr << "[SERVER] closesocket failed: " << WSAGetLastError() << '\n';
        sess->sock = INVALID_SOCKET;
    }
    sess->disconnected = true;
}

class MetricsServer {
    HelperProcess& helper_;
    Logger& logger_;
    std::mutex clientsMtx_;
    std::unordered_map<std::string, std::shared_ptr<ClientSession>> activeClients_;
    std::mutex benchMtx_;
    int activeBenchClients_ = 0;
    bool benchSeriesActive_ = false;
    ResourceSnapshot benchStart_{};

    void reply(const std::shared_ptr<ClientSession>& session, const std::string& cid,
        const std::string& id, const std::string& op, const std::string& result) {
        bool sent = send_to_client(session, "RES;" + id + ";" + result);
        logger_.log(cid, id, op, sent ? result : result + ";SEND_FAILED");
    }

    void bench_begin(const std::string& cid) {
        if (cid.empty() || cid[0] != 'L') return;
        std::lock_guard<std::mutex> lock(benchMtx_);
        if (!benchSeriesActive_) {
            benchStart_ = take_resource_snapshot();
            benchSeriesActive_ = true;
        }
    }
    void bench_end(const std::string& cid) {
        if (cid.empty() || cid[0] != 'L') return;
        std::string report;
        {
            std::lock_guard<std::mutex> lock(benchMtx_);
            if (!benchSeriesActive_) return;
            const auto end = take_resource_snapshot();
            benchSeriesActive_ = false;
            std::string cpu = (benchStart_.cpuOK && end.cpuOK && end.cpuTime100ns >= benchStart_.cpuTime100ns)
                ? std::to_string((end.cpuTime100ns - benchStart_.cpuTime100ns) / 10000.0) : "NA";
            std::string ram = end.ramOK ? std::to_string(end.workingSetKB) : "NA";
            report = "N=" + std::to_string(activeBenchClients_) + ";CPU_ms=" + cpu + ";RAM_KB=" + ram;
        }
        logger_.log("BENCH", "-", "RESOURCE_USAGE", report);
        std::cout << "[SERVER BENCH] " << report << '\n';
    }

    void broadcast_slow_alert(const std::string& id, const std::string& model, int ms) {
        std::vector<std::pair<std::string, std::shared_ptr<ClientSession>>> targets;
        {
            std::lock_guard<std::mutex> lock(clientsMtx_);
            for (const auto& [cid, sess] : activeClients_)
                if (sess->alertSub == "ALL" || sess->alertSub == model)
                    targets.emplace_back(cid, sess);
        }
        std::string evt = "EVT;SLOW;" + id + ";" + model + ";" + std::to_string(ms);
        for (const auto& [cid, sess] : targets) {
            bool sent = send_to_client(sess, evt);
            logger_.log(cid, id, "PUSH_SLOW", sent ? evt : "SEND_FAILED;DISCONNECTED");
        }
    }

public:
    MetricsServer(HelperProcess& helper, Logger& logger) : helper_(helper), logger_(logger) {}

    void handle_client(std::shared_ptr<ClientSession> session) {
        // sock залишається незмінним до cleanup; shutdown зупиняє recv.
        SOCKET s = session->sock;
        std::string buffer;
        char chunk[512];
        bool quit = false;
        while (!quit) {
            int n = recv(s, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            for (int i = 0; i < n; ++i) {
                if (chunk[i] == '\n') {
                    if (!buffer.empty() && buffer.back() == '\r') buffer.pop_back();
                    quit = process_request(session, buffer);
                    buffer.clear();
                    if (quit) break;
                }
                else {
                    buffer += chunk[i];
                    if (buffer.size() >= MAX_REQUEST) {
                        reply(session, session->clientId, "0", "OVERSIZE", "ERR;BAD_REQUEST");
                        quit = true; break; // надмірний кадр: відхилити і закрити тільки цей сеанс
                    }
                }
            }
        }
        if (!session->clientId.empty()) {
            const auto& cid = session->clientId;
            {
                std::lock_guard<std::mutex> lock(clientsMtx_);
                auto it = activeClients_.find(cid);
                if (it != activeClients_.end() && it->second == session) activeClients_.erase(it);
            }
            if (cid[0] == 'L') {
                std::lock_guard<std::mutex> lock(benchMtx_);
                if (activeBenchClients_ > 0) --activeBenchClients_;
                if (activeBenchClients_ == 0) benchSeriesActive_ = false;
            }
        }
        logger_.log(session->clientId, "-", "DISCONNECT", quit ? "CLOSED" : "EOF_OR_ERROR");
        close_session(session);
        session->finished = true;
    }

private:
    bool process_request(const std::shared_ptr<ClientSession>& session, const std::string& line) {
        auto p = split(line);
        uint64_t number = 0;
        if (p.size() < 4 || p[0] != "REQ" || !parse_num(p[1], number) || number == 0 ||
            std::any_of(line.begin(), line.end(), [](unsigned char c) { return c < 32 || c == 127; })) {
            reply(session, session->clientId, "0", "INVALID_FRAME", "ERR;BAD_REQUEST");
            return false;
        }
        const auto& id = p[1];
        const auto& cid = p[2];
        const auto& op = p[3];
        auto respond = [&](const std::string& result, const std::string& operation = "") {
            reply(session, cid, id, operation.empty() ? op : operation, result);
            };
        if (session->requestIds.count(number)) {
            respond("ERR;DUPLICATE"); return false;
        }
        if (session->requestIds.size() >= MAX_REQUEST_IDS) {
            respond("ERR;BUSY"); return true;
        }
        session->requestIds.insert(number);

        if (op == "HELLO") {
            if (p.size() != 4 || !is_valid_client_id(cid)) {
                respond("ERR;BAD_REQUEST"); return false;
            }
            if (!session->clientId.empty()) { respond("ERR;BAD_STATE"); return false; }
            bool duplicate = false;
            {
                std::lock_guard<std::mutex> lock(clientsMtx_);
                duplicate = activeClients_.count(cid) != 0;
                if (!duplicate) {
                    session->clientId = cid;
                    activeClients_[cid] = session;
                }
            }
            if (duplicate) { respond("ERR;DUPLICATE"); return false; }
            if (cid[0] == 'L') {
                std::lock_guard<std::mutex> lock(benchMtx_);
                ++activeBenchClients_;
            }
            respond("OK;WELCOME"); return false;
        }
        if (session->clientId.empty() || session->clientId != cid) {
            respond("ERR;BAD_STATE"); return false;
        }
        if (op == "QUIT") {
            if (p.size() != 4) { respond("ERR;BAD_REQUEST"); return false; }
            bench_end(cid);
            respond("OK;BYE"); return true;
        }
        if (op == "SUB_ALERT") {
            if (p.size() != 5 || (p[4] != "M1" && p[4] != "M2" && p[4] != "ALL")) {
                respond("ERR;BAD_REQUEST"); return false;
            }
            {
                std::lock_guard<std::mutex> lock(clientsMtx_);
                session->alertSub = p[4];
            }
            respond("OK;SUBSCRIBED;" + p[4]); return false;
        }
        if (op == "PROBE") {
            if (p.size() != 5 || p[4].empty()) { respond("ERR;BAD_REQUEST"); return false; }
            bench_begin(cid);
            std::string response;
            if (helper_.send_command("CMD;PROBE;" + p[4], response) && response == "ACK;PROBE;" + p[4])
                respond("OK;" + p[4]);
            else respond("ERR;HELPER_ERROR");
            return false;
        }
        if (op == "OBS") {
            int ms = 0, tokens = 0;
            if (p.size() != 9 || p[4].empty() || (p[5] != "M1" && p[5] != "M2")
                || !parse_num(p[6], ms) || ms < 1 || ms > 100000
                || !parse_num(p[7], tokens) || tokens > 100000 || (p[8] != "OK" && p[8] != "ERR")) {
                respond("ERR;BAD_REQUEST"); return false;
            }
            const auto& eventId = p[4];
            std::string cmd = "CMD;OBS;" + eventId + ";" + p[5] + ";" + std::to_string(ms)
                + ";" + std::to_string(tokens) + ";" + p[8];
            std::string response;
            if (!helper_.send_command(cmd, response)) {
                respond("ERR;HELPER_ERROR", "OBS:" + eventId); return false;
            }
            auto r = split(response);
            if (r.size() == 4 && r[0] == "ACK" && r[1] == "OBS" && r[2] == "ERR" &&
                (r[3] == "DUPLICATE" || r[3] == "BAD_REQUEST" || r[3] == "BUSY" || r[3] == "HELPER_ERROR"))
                respond("ERR;" + r[3], "OBS:" + eventId);
            else if (r.size() == 4 && r[0] == "ACK" && r[1] == "OBS" && r[2] == "OK"
                && (r[3] == "SLOW" || r[3] == "NORMAL")) {
                respond("OK;" + eventId, "OBS:" + eventId);
                if (r[3] == "SLOW") broadcast_slow_alert(eventId, p[5], ms);
            }
            else respond("ERR;HELPER_ERROR", "OBS:" + eventId);
            return false;
        }
        if (op == "STATS") {
            if (p.size() != 5 || (p[4] != "M1" && p[4] != "M2")) {
                respond("ERR;BAD_REQUEST"); return false;
            }
            std::string response;
            if (helper_.send_command("CMD;STATS;" + p[4], response)) {
                auto r = split(response);
                if (r.size() == 3 && r[0] == "ACK" && r[1] == "STATS" && r[2].rfind("total=", 0) == 0) {
                    respond("OK;" + r[2], "STATS:" + p[4]); return false;
                }
            }
            respond("ERR;HELPER_ERROR", "STATS:" + p[4]); return false;
        }
        respond("ERR;UNKNOWN_OP");
        return false;
    }
};

std::atomic<bool> stopRequested{ false };
BOOL WINAPI console_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        stopRequested = true;
        return TRUE;
    }
    return FALSE;
}

std::wstring helper_path() {
    std::wstring path(32768, L'\0');
    DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!n || n >= path.size()) return {};
    path.resize(n);
    auto slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    return path.substr(0, slash + 1) + L"Aggregator.exe";
}

struct Worker {
    std::shared_ptr<ClientSession> session;
    std::thread thread;
};
int main(int argc, char* argv[]) {
    int port = 50707;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) != "--port" || i + 1 >= argc ||
            !parse_num(std::string(argv[++i]), port) || port < 1 || port > 65535) {
            std::cerr << "Usage: MetricsServer.exe [--port 50707]\n"; return 1;
        }
    }
    WSADATA wsa{};
    int wsaRc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (wsaRc) { std::cerr << "WSAStartup failed: " << wsaRc << '\n'; return 1; }

    Logger logger;
    HelperProcess helper;
    std::cout << "[SERVER] MetricsServer PID = " << GetCurrentProcessId() << '\n';
    auto path = helper_path();
    if (!logger.ready() || path.empty() || !helper.start(path)) {
        std::cerr << "[SERVER] Startup failed (journal or Aggregator.exe)\n";
        WSACleanup(); return 1;
    }

    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    auto cleanup = [&]() {
        if (listenSock != INVALID_SOCKET) closesocket(listenSock);
        helper.stop();
        WSACleanup();
        };
    if (listenSock == INVALID_SOCKET) {
        std::cerr << "[SERVER] socket failed: " << WSAGetLastError() << '\n';
        cleanup(); return 1;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1
        || bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR
        || listen(listenSock, SOMAXCONN) == SOCKET_ERROR) {
        std::cerr << "[SERVER] Bind/listen failed: " << WSAGetLastError() << '\n';
        cleanup(); return 1;
    }
    if (!SetConsoleCtrlHandler(console_handler, TRUE)) {
        std::cerr << "[SERVER] SetConsoleCtrlHandler failed: " << GetLastError() << '\n';
        cleanup(); return 1;
    }

    MetricsServer server(helper, logger);
    std::vector<Worker> workers;
    workers.reserve(MAX_SESSIONS);
    std::cout << "[SERVER] Listening on 127.0.0.1:" << port << " (Ctrl+C to stop)" << std::endl;
    int exitCode = 0;
    while (!stopRequested) {
        for (auto it = workers.begin(); it != workers.end();) {
            if (it->session->finished) { it->thread.join(); it = workers.erase(it); }
            else ++it;
        }
        fd_set readSet;
        FD_ZERO(&readSet); FD_SET(listenSock, &readSet);
        timeval tv{ 0, 200000 };
        int ready = select(0, &readSet, nullptr, nullptr, &tv);
        if (stopRequested) break;
        if (ready == SOCKET_ERROR) {
            std::cerr << "[SERVER] select failed: " << WSAGetLastError() << '\n'; exitCode = 1; break;
        }
        if (ready == 0 || stopRequested) continue;
        SOCKET clientSock = accept(listenSock, nullptr, nullptr);
        if (clientSock == INVALID_SOCKET) {
            std::cerr << "[SERVER] accept failed: " << WSAGetLastError() << '\n'; exitCode = 1; break;
        }
        if (setsockopt(clientSock, SOL_SOCKET, SO_SNDTIMEO,
            reinterpret_cast<const char*>(&SEND_TIMEOUT_MS), sizeof(SEND_TIMEOUT_MS)) == SOCKET_ERROR) {
            logger.log("-", "-", "ACCEPT", "ERR;SET_TIMEOUT"); closesocket(clientSock); continue;
        }
        if (workers.size() >= MAX_SESSIONS) {
            send_all_tcp(clientSock, "RES;0;ERR;BUSY\n");
            logger.log("-", "-", "ACCEPT", "ERR;BUSY"); closesocket(clientSock); continue;
        }
        auto session = std::make_shared<ClientSession>(clientSock);
        try {
            std::thread t(&MetricsServer::handle_client, &server, session);
            workers.push_back({ session, std::move(t) });
        }
        catch (const std::exception& e) {
            logger.log("-", "-", "ACCEPT", std::string("ERR;THREAD;") + e.what());
            close_session(session);
        }
    }

    // Спочатку припиняємо нові з'єднання, потім розблоковуємо і join потоки.
    closesocket(listenSock);
    listenSock = INVALID_SOCKET;
    for (auto& w : workers) request_disconnect(w.session);
    for (auto& w : workers) if (w.thread.joinable()) w.thread.join();
    cleanup();
    SetConsoleCtrlHandler(console_handler, FALSE);
    logger.log("-", "-", "SHUTDOWN", "CLOSED");
    return exitCode;
}
