#define WIN32_LEAN_AND_MEAN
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
#include <mutex>
#include <thread>
#include <chrono>
#include <iomanip>
#include <atomic>
#include <memory>

#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "Psapi.lib")
апвап
// ============================================================================
// 1. Утиліти: час, парсинг рядків, валідація client_id, ресурси, журнал
// ============================================================================

std::string current_timestamp() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t t = system_clock::to_time_t(now);
    std::tm tm_buf{};
    localtime_s(&tm_buf, &t);

    std::ostringstream oss;
    oss << std::put_time(&tm_buf, "%Y-%m-%d %H:%M:%S")
        << "." << std::setfill('0') << std::setw(3) << ms.count();
    return oss.str();
}

std::vector<std::string> split(const std::string& s, char delim = ';') {
    std::vector<std::string> parts;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, delim)) {
        parts.push_back(item);
    }
    if (!s.empty() && s.back() == delim) {
        parts.push_back("");
    }
    return parts;
}

bool is_valid_int(const std::string& s, int& out) {
    if (s.empty()) return false;
    try {
        size_t pos = 0;
        out = std::stoi(s, &pos);
        return pos == s.size();
    }
    catch (...) {
        return false;
    }
}

// Дозволені ідентифікатори клієнтів: A, B, C або L1..L10
bool is_valid_client_id(const std::string& cid) {
    if (cid == "A" || cid == "B" || cid == "C") return true;
    if (cid.size() >= 2 && cid[0] == 'L') {
        int num = 0;
        if (is_valid_int(cid.substr(1), num) && num >= 1 && num <= 10) {
            return true;
        }
    }
    return false;
}

struct ResourceSnapshot {
    uint64_t cpuTime100ns = 0;
    size_t workingSetKB = 0;
};

ResourceSnapshot take_resource_snapshot() {
    ResourceSnapshot snap{};
    HANDLE hProc = GetCurrentProcess();

    FILETIME ftCreation{}, ftExit{}, ftKernel{}, ftUser{};
    if (GetProcessTimes(hProc, &ftCreation, &ftExit, &ftKernel, &ftUser)) {
        ULARGE_INTEGER k{}, u{};
        k.LowPart = ftKernel.dwLowDateTime;
        k.HighPart = ftKernel.dwHighDateTime;
        u.LowPart = ftUser.dwLowDateTime;
        u.HighPart = ftUser.dwHighDateTime;
        snap.cpuTime100ns = k.QuadPart + u.QuadPart;
    }

    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(hProc, &pmc, sizeof(pmc))) {
        snap.workingSetKB = pmc.WorkingSetSize / 1024;
    }
    return snap;
}

class Logger {
    std::ofstream file_;
    std::mutex mtx_;
    DWORD pid_;
public:
    Logger(const std::string& filename) : pid_(GetCurrentProcessId()) {
        file_.open(filename, std::ios::out | std::ios::trunc);
        if (file_.is_open()) {
            file_ << "time,pid,role,client_id,id_or_event,operation,result\n";
            file_.flush();
        }
    }

    void log(const std::string& client_id, const std::string& id_or_evt,
        const std::string& op, const std::string& result) {
        std::lock_guard<std::mutex> lock(mtx_);
        std::string ts = current_timestamp();
        if (file_.is_open()) {
            file_ << ts << "," << pid_ << ",SERVER,"
                << (client_id.empty() ? "-" : client_id) << ","
                << (id_or_evt.empty() ? "-" : id_or_evt) << ","
                << op << "," << result << "\n";
            file_.flush();
        }
    }
};

// ============================================================================
// 2. Взаємодія з дочірнім процесом Aggregator.exe через Anonymous Pipes
// ============================================================================

class HelperProcess {
    HANDLE hChildInWrite_ = INVALID_HANDLE_VALUE;
    HANDLE hChildOutRead_ = INVALID_HANDLE_VALUE;
    HANDLE hProcess_ = INVALID_HANDLE_VALUE;
    DWORD childPid_ = 0;
    std::mutex pipeMtx_;
    std::atomic<bool> alive_{ false };

public:
    ~HelperProcess() {
        stop();
    }

    bool start(const std::wstring& exePath) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        sa.lpSecurityDescriptor = nullptr;

        HANDLE hChildInRead = INVALID_HANDLE_VALUE;
        HANDLE hChildOutWrite = INVALID_HANDLE_VALUE;

        if (!CreatePipe(&hChildInRead, &hChildInWrite_, &sa, 0)) {
            std::cerr << "[SERVER] CreatePipe 1 failed: " << GetLastError() << "\n";
            return false;
        }
        if (!CreatePipe(&hChildOutRead_, &hChildOutWrite, &sa, 0)) {
            std::cerr << "[SERVER] CreatePipe 2 failed: " << GetLastError() << "\n";
            CloseHandle(hChildInRead);
            CloseHandle(hChildInWrite_);
            return false;
        }

        SetHandleInformation(hChildInWrite_, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(hChildOutRead_, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = hChildInRead;
        si.hStdOutput = hChildOutWrite;
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);

        PROCESS_INFORMATION pi{};
        std::wstring cmdLine = L"\"" + exePath + L"\"";

        BOOL ok = CreateProcessW(
            nullptr,
            &cmdLine[0],
            nullptr,
            nullptr,
            TRUE,
            0,
            nullptr,
            nullptr,
            &si,
            &pi
        );

        CloseHandle(hChildInRead);
        CloseHandle(hChildOutWrite);

        if (!ok) {
            std::cerr << "[SERVER] CreateProcessW(Aggregator.exe) failed: " << GetLastError() << "\n";
            CloseHandle(hChildInWrite_);
            CloseHandle(hChildOutRead_);
            return false;
        }

        CloseHandle(pi.hThread);
        hProcess_ = pi.hProcess;
        childPid_ = pi.dwProcessId;
        alive_ = true;

        std::cout << "[SERVER] Aggregator started successfully. PID = " << childPid_ << "\n";
        return true;
    }

    // Синхронний обмін із помічником: гібридне очікування + інвалідація при тайм-ауті
    bool send_command(const std::string& cmd, std::string& reply, int timeoutMs = 10000) {
        std::lock_guard<std::mutex> lock(pipeMtx_);
        if (!alive_) return false;

        std::string msg = cmd + "\n";
        DWORD totalWritten = 0;
        while (totalWritten < msg.size()) {
            DWORD written = 0;
            BOOL ok = WriteFile(
                hChildInWrite_,
                msg.data() + totalWritten,
                static_cast<DWORD>(msg.size() - totalWritten),
                &written,
                nullptr
            );
            if (!ok || written == 0) {
                alive_ = false;
                return false;
            }
            totalWritten += written;
        }

        reply.clear();
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        int spinCount = 0;

        while (true) {
            DWORD avail = 0;
            if (!PeekNamedPipe(hChildOutRead_, nullptr, 0, nullptr, &avail, nullptr)) {
                alive_ = false;
                return false;
            }

            if (avail == 0) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    std::cerr << "[SERVER] Timeout (" << timeoutMs << " ms) waiting for Aggregator reply!\n";
                    alive_ = false; // Обов'язково виводимо помічника з ладу, щоб уникнути зсуву відповідей
                    return false;
                }
                // Спочатку крутимось без сну (щоб не зловити 15 мс квант Windows у тесті T7)
                if (spinCount < 2000) {
                    YieldProcessor();
                    ++spinCount;
                }
                else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                continue;
            }

            spinCount = 0;
            char ch = 0;
            DWORD bytesRead = 0;
            BOOL ok = ReadFile(hChildOutRead_, &ch, 1, &bytesRead, nullptr);
            if (!ok || bytesRead == 0) {
                alive_ = false;
                return false;
            }
            if (ch == '\n') break;
            if (ch != '\r') reply.push_back(ch);
            if (reply.size() > 4096) {
                alive_ = false;
                return false;
            }
        }
        return true;
    }

    void stop() {
        if (hChildInWrite_ != INVALID_HANDLE_VALUE) {
            CloseHandle(hChildInWrite_);
            hChildInWrite_ = INVALID_HANDLE_VALUE;
        }
        if (hProcess_ != INVALID_HANDLE_VALUE) {
            WaitForSingleObject(hProcess_, 3000);
            CloseHandle(hProcess_);
            hProcess_ = INVALID_HANDLE_VALUE;
        }
        if (hChildOutRead_ != INVALID_HANDLE_VALUE) {
            CloseHandle(hChildOutRead_);
            hChildOutRead_ = INVALID_HANDLE_VALUE;
        }
        alive_ = false;
    }

    DWORD pid() const { return childPid_; }
    bool is_alive() const { return alive_; }
};

// ============================================================================
// 3. Мережевий рівень TCP та управління клієнтськими сесіями
// ============================================================================

struct ClientSession {
    SOCKET sock;
    std::string clientId;
    std::string alertSub = "NONE";
    std::mutex sendMtx;
    bool disconnected = false;
};

bool send_all_tcp(SOCKET s, const std::string& data) {
    int total = 0;
    int len = static_cast<int>(data.size());
    while (total < len) {
        int n = send(s, data.data() + total, len - total, 0);
        if (n == SOCKET_ERROR || n == 0) return false;
        total += n;
    }
    return true;
}

void send_to_client(std::shared_ptr<ClientSession> session, const std::string& line) {
    std::lock_guard<std::mutex> lock(session->sendMtx);
    if (!session->disconnected) {
        if (!send_all_tcp(session->sock, line + "\n")) {
            session->disconnected = true;
        }
    }
}

class MetricsServer {
    HelperProcess& helper_;
    Logger& logger_;
    std::mutex clientsMtx_;
    std::unordered_map<std::string, std::shared_ptr<ClientSession>> activeClients_;

    // Замір ресурсів CPU/RAM сервера під час активної фази тесту T7
    std::mutex benchMtx_;
    int activeBenchClients_ = 0;
    bool benchSeriesActive_ = false;
    ResourceSnapshot benchStartSnap_{};

public:
    MetricsServer(HelperProcess& helper, Logger& logger)
        : helper_(helper), logger_(logger) {}

    void broadcast_slow_alert(const std::string& eventId, const std::string& model, int ms) {
        std::string evtMsg = "EVT;SLOW;" + eventId + ";" + model + ";" + std::to_string(ms);
        std::vector<std::shared_ptr<ClientSession>> targets;

        {
            std::lock_guard<std::mutex> lock(clientsMtx_);
            for (auto& [id, sess] : activeClients_) {
                if (sess->alertSub == "ALL" || sess->alertSub == model) {
                    targets.push_back(sess);
                }
            }
        }

        for (auto& sess : targets) {
            send_to_client(sess, evtMsg);
            logger_.log(sess->clientId, eventId, "PUSH_SLOW", evtMsg);
        }
    }

    void handle_client(SOCKET clientSock) {
        auto session = std::make_shared<ClientSession>();
        session->sock = clientSock;

        std::string buffer;
        char chunk[512];

        while (true) {
            int n = recv(clientSock, chunk, sizeof(chunk), 0);
            if (n <= 0) {
                break;
            }

            buffer.append(chunk, n);
            if (buffer.size() > 2048) {
                break;
            }

            size_t pos;
            while ((pos = buffer.find('\n')) != std::string::npos) {
                std::string line = buffer.substr(0, pos);
                buffer.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.empty()) continue;

                bool shouldQuit = process_request(session, line);
                if (shouldQuit) {
                    goto cleanup;
                }
            }
        }

    cleanup:
        if (!session->clientId.empty()) {
            {
                std::lock_guard<std::mutex> lock(clientsMtx_);
                auto it = activeClients_.find(session->clientId);
                if (it != activeClients_.end() && it->second == session) {
                    activeClients_.erase(it);
                }
            }
            std::cout << "[SERVER] Client disconnected: " << session->clientId << "\n";
            logger_.log(session->clientId, "-", "DISCONNECT", "CLOSED");

            if (session->clientId[0] == 'L') {
                std::lock_guard<std::mutex> lock(benchMtx_);
                if (activeBenchClients_ > 0) {
                    activeBenchClients_--;
                }
            }
        }
        shutdown(clientSock, SD_BOTH);
        closesocket(clientSock);
    }

private:
    bool process_request(std::shared_ptr<ClientSession> session, const std::string& line) {
        auto parts = split(line, ';');
        if (parts.size() < 4 || parts[0] != "REQ") {
            send_to_client(session, "RES;0;ERR;BAD_REQUEST");
            logger_.log(session->clientId, "0", "INVALID_FRAME", "ERR;BAD_REQUEST");
            return false;
        }

        const std::string& reqId = parts[1];
        const std::string& cid = parts[2];
        const std::string& op = parts[3];

        // 1. Команда HELLO
        if (op == "HELLO") {
            if (!is_valid_client_id(cid)) {
                send_to_client(session, "RES;" + reqId + ";ERR;BAD_REQUEST");
                logger_.log(cid, reqId, "HELLO", "ERR;BAD_REQUEST");
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(clientsMtx_);
                if (activeClients_.count(cid)) {
                    send_to_client(session, "RES;" + reqId + ";ERR;DUPLICATE");
                    logger_.log(cid, reqId, "HELLO", "ERR;DUPLICATE");
                    return false;
                }
                session->clientId = cid;
                activeClients_[cid] = session;
            }

            if (cid[0] == 'L') {
                std::lock_guard<std::mutex> lock(benchMtx_);
                activeBenchClients_++;
            }

            std::cout << "[SERVER] Client registered: " << cid << "\n";
            send_to_client(session, "RES;" + reqId + ";OK;WELCOME");
            logger_.log(cid, reqId, "HELLO", "OK");
            return false;
        }

        if (session->clientId.empty() || session->clientId != cid) {
            send_to_client(session, "RES;" + reqId + ";ERR;BAD_STATE");
            logger_.log(cid, reqId, op, "ERR;BAD_STATE");
            return false;
        }

        // 2. Команда QUIT
        if (op == "QUIT") {
            // Замір кінця серії T7: фіксуємо RAM і CPU ДО відключення клієнтів (на першому QUIT)
            if (cid[0] == 'L') {
                std::lock_guard<std::mutex> lock(benchMtx_);
                if (benchSeriesActive_) {
                    benchSeriesActive_ = false;
                    ResourceSnapshot endSnap = take_resource_snapshot();
                    double cpuMs = static_cast<double>(endSnap.cpuTime100ns - benchStartSnap_.cpuTime100ns) / 10000.0;
                    std::cout << "\n[SERVER BENCH METRICS (N=" << activeBenchClients_ << ")] "
                        << "CPU_delta = " << std::fixed << std::setprecision(2) << cpuMs
                        << " ms | RAM (Working Set) = " << endSnap.workingSetKB << " KB\n\n";
                    logger_.log("BENCH", "-", "RESOURCE_USAGE",
                        "N=" + std::to_string(activeBenchClients_) +
                        ";CPU_ms=" + std::to_string(cpuMs) +
                        ";RAM_KB=" + std::to_string(endSnap.workingSetKB));
                }
            }

            send_to_client(session, "RES;" + reqId + ";OK;BYE");
            logger_.log(cid, reqId, "QUIT", "OK");
            return true;
        }

        // 3. Команда PROBE;<token>
        if (op == "PROBE") {
            if (parts.size() != 5 || parts[4].empty()) {
                send_to_client(session, "RES;" + reqId + ";ERR;BAD_REQUEST");
                return false;
            }

            // Замір старту серії T7: усі L1..LN вже підключені, починається серія PROBE
            if (cid[0] == 'L') {
                std::lock_guard<std::mutex> lock(benchMtx_);
                if (!benchSeriesActive_) {
                    benchSeriesActive_ = true;
                    benchStartSnap_ = take_resource_snapshot();
                }
            }

            std::string reply;
            if (!helper_.send_command("CMD;PROBE;" + parts[4], reply, 10000)) {
                send_to_client(session, "RES;" + reqId + ";ERR;HELPER_ERROR");
                logger_.log(cid, reqId, "PROBE", "ERR;HELPER_ERROR");
                return false;
            }
            auto rParts = split(reply, ';');
            if (rParts.size() == 3 && rParts[0] == "ACK" && rParts[1] == "PROBE") {
                send_to_client(session, "RES;" + reqId + ";OK;" + rParts[2]);
                logger_.log(cid, reqId, "PROBE", "OK");
            }
            else {
                send_to_client(session, "RES;" + reqId + ";ERR;HELPER_ERROR");
                logger_.log(cid, reqId, "PROBE", "ERR;HELPER_ERROR");
            }
            return false;
        }

        // 4. Команда SUB_ALERT;<M1|M2|ALL>
        if (op == "SUB_ALERT") {
            if (parts.size() != 5 || (parts[4] != "M1" && parts[4] != "M2" && parts[4] != "ALL")) {
                send_to_client(session, "RES;" + reqId + ";ERR;BAD_REQUEST");
                logger_.log(cid, reqId, "SUB_ALERT", "ERR;BAD_REQUEST");
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(clientsMtx_);
                session->alertSub = parts[4];
            }
            send_to_client(session, "RES;" + reqId + ";OK;SUBSCRIBED;" + parts[4]);
            logger_.log(cid, reqId, "SUB_ALERT", "OK;" + parts[4]);
            return false;
        }

        // 5. Команда OBS;<event_id>;<model>;<ms>;<tokens>;<status>
        if (op == "OBS") {
            if (parts.size() != 9) {
                send_to_client(session, "RES;" + reqId + ";ERR;BAD_REQUEST");
                logger_.log(cid, reqId, "OBS", "ERR;BAD_REQUEST");
                return false;
            }
            const std::string& eventId = parts[4];
            const std::string& model = parts[5];
            int ms = 0, tokens = 0;
            const std::string& status = parts[8];

            bool valid = !eventId.empty()
                && (model == "M1" || model == "M2")
                && is_valid_int(parts[6], ms) && (ms >= 1 && ms <= 100000)
                && is_valid_int(parts[7], tokens) && (tokens >= 0 && tokens <= 100000)
                && (status == "OK" || status == "ERR");

            if (!valid) {
                send_to_client(session, "RES;" + reqId + ";ERR;BAD_REQUEST");
                logger_.log(cid, reqId, "OBS:" + eventId, "ERR;BAD_REQUEST");
                return false;
            }

            std::string helperCmd = "CMD;OBS;" + eventId + ";" + model + ";" +
                std::to_string(ms) + ";" + std::to_string(tokens) + ";" + status;
            std::string reply;
            if (!helper_.send_command(helperCmd, reply, 10000)) {
                send_to_client(session, "RES;" + reqId + ";ERR;HELPER_ERROR");
                logger_.log(cid, reqId, "OBS:" + eventId, "ERR;HELPER_ERROR");
                return false;
            }

            auto rParts = split(reply, ';');
            if (rParts.size() == 4 && rParts[0] == "ACK" && rParts[1] == "OBS") {
                if (rParts[2] == "ERR") {
                    send_to_client(session, "RES;" + reqId + ";ERR;" + rParts[3]);
                    logger_.log(cid, reqId, "OBS:" + eventId, "ERR;" + rParts[3]);
                }
                else {
                    send_to_client(session, "RES;" + reqId + ";OK;" + eventId);
                    logger_.log(cid, reqId, "OBS:" + eventId, "OK");
                    if (rParts[3] == "SLOW") {
                        broadcast_slow_alert(eventId, model, ms);
                    }
                }
            }
            else {
                send_to_client(session, "RES;" + reqId + ";ERR;HELPER_ERROR");
                logger_.log(cid, reqId, "OBS:" + eventId, "ERR;HELPER_ERROR");
            }
            return false;
        }

        // 6. Команда STATS;<M1|M2>
        if (op == "STATS") {
            if (parts.size() != 5 || (parts[4] != "M1" && parts[4] != "M2")) {
                send_to_client(session, "RES;" + reqId + ";ERR;BAD_REQUEST");
                logger_.log(cid, reqId, "STATS", "ERR;BAD_REQUEST");
                return false;
            }
            std::string reply;
            if (!helper_.send_command("CMD;STATS;" + parts[4], reply, 10000)) {
                send_to_client(session, "RES;" + reqId + ";ERR;HELPER_ERROR");
                logger_.log(cid, reqId, "STATS:" + parts[4], "ERR;HELPER_ERROR");
                return false;
            }
            auto rParts = split(reply, ';');
            if (rParts.size() == 3 && rParts[0] == "ACK" && rParts[1] == "STATS") {
                send_to_client(session, "RES;" + reqId + ";OK;" + rParts[2]);
                logger_.log(cid, reqId, "STATS:" + parts[4], "OK");
            }
            else {
                send_to_client(session, "RES;" + reqId + ";ERR;HELPER_ERROR");
                logger_.log(cid, reqId, "STATS:" + parts[4], "ERR;HELPER_ERROR");
            }
            return false;
        }

        send_to_client(session, "RES;" + reqId + ";ERR;UNKNOWN_OP");
        logger_.log(cid, reqId, op, "ERR;UNKNOWN_OP");
        return false;
    }
};

// ============================================================================
// 4. Точка входу main()
// ============================================================================

int main(int argc, char* argv[]) {
    int port = 50707;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--port") {
            port = std::stoi(argv[i + 1]);
        }
    }

    std::cout << "[SERVER] Starting MetricsServer. PID = " << GetCurrentProcessId() << "\n";

    WSADATA wsa{};
    int wsaRc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (wsaRc != 0) {
        std::cerr << "[SERVER] WSAStartup failed: " << wsaRc << "\n";
        return 1;
    }

    Logger logger("journal.csv");
    HelperProcess helper;

    if (!helper.start(L"Aggregator.exe")) {
        std::cerr << "[SERVER] Cannot start Aggregator.exe. Make sure it is compiled in the same folder.\n";
        WSACleanup();
        return 1;
    }

    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock == INVALID_SOCKET) {
        std::cerr << "[SERVER] socket() failed: " << WSAGetLastError() << "\n";
        helper.stop();
        WSACleanup();
        return 1;
    }

    SetHandleInformation((HANDLE)listenSock, HANDLE_FLAG_INHERIT, 0);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        std::cerr << "[SERVER] bind() failed: " << WSAGetLastError() << "\n";
        closesocket(listenSock);
        helper.stop();
        WSACleanup();
        return 1;
    }

    if (listen(listenSock, SOMAXCONN) == SOCKET_ERROR) {
        std::cerr << "[SERVER] listen() failed: " << WSAGetLastError() << "\n";
        closesocket(listenSock);
        helper.stop();
        WSACleanup();
        return 1;
    }

    std::cout << "[SERVER] Listening on 127.0.0.1:" << port << "\n";
    std::cout << "[SERVER] Press Ctrl+C to stop.\n";

    MetricsServer server(helper, logger);

    while (true) {
        SOCKET clientSock = accept(listenSock, nullptr, nullptr);
        if (clientSock == INVALID_SOCKET) {
            std::cerr << "[SERVER] accept() error: " << WSAGetLastError() << "\n";
            break;
        }
        SetHandleInformation((HANDLE)clientSock, HANDLE_FLAG_INHERIT, 0);
        std::thread(&MetricsServer::handle_client, &server, clientSock).detach();
    }

    closesocket(listenSock);
    helper.stop();
    WSACleanup();
    return 0;
}