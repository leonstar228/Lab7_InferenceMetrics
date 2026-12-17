#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <iomanip>
#include <charconv>
#include <cstdint>
#include <unordered_set>
#pragma comment(lib, "Ws2_32.lib")

using Clock = std::chrono::steady_clock;
constexpr size_t MAX_REQUEST = 512, MAX_REPLY = 4096;
constexpr auto REQUEST_TIMEOUT = std::chrono::seconds(10);
constexpr int PROBES_PER_CLIENT = 50;

std::vector<std::string> split_ws(const std::string& s) {
    std::vector<std::string> parts;
    std::istringstream stream(s);
    std::string word;
    while (stream >> word) parts.push_back(word);
    return parts;
}
std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;) {
        size_t end = s.find(';', start);
        parts.push_back(s.substr(start, end - start));
        if (end == std::string::npos) return parts;
        start = end + 1;
    }
}
template<class T> bool parse_num(const std::string& s, T& n) {
    if (s.empty()) return false;
    for (char c : s) if (c < '0' || c > '9') return false;
    auto r = std::from_chars(s.data(), s.data() + s.size(), n);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size();
}
bool valid_id(const std::string& cid) {
    if (cid == "A" || cid == "B" || cid == "C") return true;
    for (int n = 1; n <= 10; ++n) if (cid == "L" + std::to_string(n)) return true;
    return false;
}

bool wait_ready(SOCKET s, bool writing, Clock::time_point deadline) {
    auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - Clock::now()).count();
    if (remaining <= 0) return false;
    timeval tv{ static_cast<long>(remaining / 1000000), static_cast<long>(remaining % 1000000) };
    fd_set set;
    FD_ZERO(&set); FD_SET(s, &set);
    return select(0, writing ? nullptr : &set, writing ? &set : nullptr, nullptr, &tv) > 0;
}
bool send_all_tcp(SOCKET s, const std::string& data, Clock::time_point deadline) {
    size_t total = 0;
    while (total < data.size()) {
        if (!wait_ready(s, true, deadline)) return false;
        int n = send(s, data.data() + total, static_cast<int>(data.size() - total), 0);
        if (n <= 0) return false;
        total += static_cast<size_t>(n);
    }
    return true;
}

// Окреме читання завершеного кадру, підтримка фрагментації TCP.
// У режимі інтерактивного очікування подій deadline не задається.
bool recv_line_tcp(SOCKET s, std::string& out, const Clock::time_point* deadline = nullptr) {
    out.clear();
    for (;;) {
        if (deadline && !wait_ready(s, false, *deadline)) return false;
        char ch = 0;
        int n = recv(s, &ch, 1, 0);
        if (n <= 0) return false;
        if (ch == '\n') {
            if (!out.empty() && out.back() == '\r') out.pop_back();
            return out.find_first_of("\r\0", 0, 2) == std::string::npos;
        }
        out += ch;
        if (out.size() >= MAX_REPLY) return false;
    }
}

SOCKET connect_to_server(int port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    DWORD sendTimeout = 1000;
    if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1 ||
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendTimeout), sizeof(sendTimeout)) == SOCKET_ERROR ||
        connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(s); return INVALID_SOCKET;
    }
    return s;
}
void close_socket(SOCKET& s) {
    if (s != INVALID_SOCKET) {
        shutdown(s, SD_BOTH);
        closesocket(s);
        s = INVALID_SOCKET;
    }
}

bool exchange(SOCKET s, const std::string& command, std::string& response) {
    auto deadline = Clock::now() + REQUEST_TIMEOUT;
    return send_all_tcp(s, command + "\n", deadline) && recv_line_tcp(s, response, &deadline);
}

int run_interactive(int port, const std::string& clientId) {
    std::cout << "[CLIENT " << clientId << "] PID = " << GetCurrentProcessId() << '\n';
    SOCKET sock = connect_to_server(port);
    if (sock == INVALID_SOCKET) {
        std::cerr << "[CLIENT] Failed to connect\n"; return 1;
    }
    std::string hello;
    if (!exchange(sock, "REQ;1;" + clientId + ";HELLO", hello) || hello != "RES;1;OK;WELCOME") {
        std::cerr << "[CLIENT] HELLO failed: " << hello << '\n';
        close_socket(sock); return 1;
    }
    std::cout << "<<< " << hello << '\n';

    std::mutex stateMtx, printMtx;
    std::condition_variable responseCv;
    bool closed = false, pending = false, ready = false, raw = false;
    bool stopping = false;
    std::string expectedId, response;

    // Єдиний потік читання приймає RES і EVT, навіть коли команда не вводиться.
    std::thread reader([&]() {
        std::string line;
        while (recv_line_tcp(sock, line)) {
            auto p = split(line);
            if (p.size() >= 2 && p[0] == "EVT") {
                std::lock_guard<std::mutex> lock(printMtx);
                std::cout << "\n[ALERT PUSH] <<< " << line << "\n" << std::flush;
                continue;
            }
            if (p.size() >= 3 && p[0] == "RES" && (p[2] == "OK" || p[2] == "ERR")) {
                bool accepted = false;
                {
                    std::lock_guard<std::mutex> lock(stateMtx);
                    if (pending && !ready && (raw || p[1] == expectedId)) {
                        response = line; ready = true; accepted = true;
                    }
                }
                if (accepted) responseCv.notify_all();
                else {
                    std::lock_guard<std::mutex> lock(printMtx);
                    std::cerr << "[CLIENT] Unexpected response: " << line << '\n';
                }
            }
            else {
                std::lock_guard<std::mutex> lock(printMtx);
                std::cerr << "[CLIENT] Invalid response: " << line << '\n';
            }
        }
        bool notifyUser;
        {
            std::lock_guard<std::mutex> lock(stateMtx);
            closed = true;
            notifyUser = !stopping;
        }
        responseCv.notify_all();
        if (notifyUser) {
            std::lock_guard<std::mutex> lock(printMtx);
            std::cout << "\n[CLIENT] Connection closed. Press Enter to exit.\n" << std::flush;
        }
        });

    // RAW навмисно дозволяє сформувати неправильний запит для T4.
    std::cout << "\nAvailable commands:\n"
        << "  PROBE <token>\n  OBS <event_id> <M1|M2> <ms> <tokens> <OK|ERR>\n"
        << "  SUB_ALERT <M1|M2|ALL>\n  STATS <M1|M2>\n"
        << "  RAW <raw_protocol_line>\n  QUIT\n";
    uint64_t counter = 2;
    std::unordered_set<uint64_t> usedIds{ 1 };
    int result = 0;
    std::string input;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(stateMtx);
            if (closed) break;
        }
        {
            std::lock_guard<std::mutex> lock(printMtx);
            std::cout << "> " << std::flush;
        }
        if (!std::getline(std::cin, input)) break;
        {
            std::lock_guard<std::mutex> lock(stateMtx);
            if (closed) break;
        }
        auto tokens = split_ws(input);
        if (tokens.empty()) continue;
        bool isRaw = tokens[0] == "RAW";
        std::string wire, id;
        if (isRaw) {
            auto pos = input.find(' ');
            wire = pos == std::string::npos ? "" : input.substr(pos + 1);
            auto fields = split(wire);
            uint64_t n = 0;
            if (fields.size() >= 2 && parse_num(fields[1], n) && n) usedIds.insert(n);
            if (wire.size() > 8192) { std::cerr << "RAW too long\n"; continue; }
        }
        else {
            bool invalid = false;
            for (const auto& t : tokens)
                if (t.find_first_of(";\r\n\0", 0, 4) != std::string::npos) invalid = true;
            if (invalid) { std::cerr << "Invalid delimiter in argument; use RAW for T4\n"; continue; }
            while (usedIds.count(counter)) ++counter;
            id = std::to_string(counter++);
            usedIds.insert(counter - 1);
            wire = "REQ;" + id + ";" + clientId;
            for (const auto& t : tokens) wire += ";" + t;
            if (wire.size() + 1 > MAX_REQUEST) { std::cerr << "Request exceeds 512 bytes\n"; continue; }
        }

        {
            std::lock_guard<std::mutex> lock(stateMtx);
            if (closed) break;
            raw = isRaw; expectedId = id; response.clear();
            ready = false; pending = true;
            // Не виводити повідомлення про розрив при нормальному QUIT.
            if (!isRaw && tokens[0] == "QUIT" && tokens.size() == 1) stopping = true;
        }
        auto deadline = Clock::now() + REQUEST_TIMEOUT;
        if (!send_all_tcp(sock, wire + "\n", deadline)) {
            std::cerr << "[CLIENT] Send failed; result unknown\n";
            result = 1; break;
        }
        std::string received;
        {
            std::unique_lock<std::mutex> lock(stateMtx);
            responseCv.wait_until(lock, deadline, [&]() { return ready || closed; });
            pending = false;
            if (!ready) {
                std::cerr << "[CLIENT] Timeout/disconnect; operation result unknown. No automatic retry.\n";
                result = 1; break;
            }
            received = response;
            // Якщо справжній QUIT відхилено, сеанс може працювати далі.
            if (stopping && received != "RES;" + id + ";OK;BYE") stopping = false;
        }
        {
            std::lock_guard<std::mutex> lock(printMtx);
            std::cout << "<<< " << received << '\n';
        }
        if (!isRaw && tokens[0] == "QUIT" && received == "RES;" + id + ";OK;BYE") break;
        if (received.find(";ERR;HELPER_ERROR") != std::string::npos && !isRaw && tokens[0] == "OBS")
            std::cerr << "[CLIENT] OBS not confirmed; check STATS/ID before repeating.\n";
    }
    {
        std::lock_guard<std::mutex> lock(stateMtx);
        stopping = true;
    }
    // Спочатку shutdown розблоковує reader; закриваємо SOCKET після join.
    shutdown(sock, SD_BOTH);
    if (reader.joinable()) reader.join();
    close_socket(sock);
    return result;
}

int run_benchmark(int port, int numClients) {
    std::cout << "[BENCH] N=" << numClients << ", probes=" << PROBES_PER_CLIENT << " per client\n";
    std::vector<SOCKET> sockets(numClients, INVALID_SOCKET);
    for (int i = 0; i < numClients; ++i) {
        sockets[i] = connect_to_server(port);
        std::string cid = "L" + std::to_string(i + 1), response;
        if (sockets[i] == INVALID_SOCKET ||
            !exchange(sockets[i], "REQ;1;" + cid + ";HELLO", response) ||
            response != "RES;1;OK;WELCOME") {
            std::cerr << "[BENCH] HELLO failed for " << cid << '\n';
            for (auto& s : sockets) close_socket(s);
            return 1;
        }
    }

    std::atomic<int> successes{ 0 }, errors{ 0 }, unsent{ 0 };
    std::atomic<long long> totalRttMicros{ 0 };
    std::mutex startMtx;
    std::condition_variable startCv;
    bool start = false, cancel = false;
    std::vector<std::thread> workers;
    workers.reserve(numClients);

    try {
        for (int i = 0; i < numClients; ++i) {
            workers.emplace_back([&, i]() {
                {
                    std::unique_lock<std::mutex> lock(startMtx);
                    startCv.wait(lock, [&]() { return start || cancel; });
                    if (cancel) return;
                }
                SOCKET s = sockets[i];
                auto cid = "L" + std::to_string(i + 1);
                for (int p = 1; p <= PROBES_PER_CLIENT; ++p) {
                    auto id = std::to_string(p + 1), token = cid + "_t" + std::to_string(p);
                    std::string msg = "REQ;" + id + ";" + cid + ";PROBE;" + token;
                    std::string response;
                    auto t0 = Clock::now();
                    bool got = exchange(s, msg, response);
                    auto t1 = Clock::now();
                    if (got && response == "RES;" + id + ";OK;" + token) {
                        totalRttMicros += std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
                        ++successes;
                    }
                    else {
                        ++errors;
                        if (!got || response.rfind("RES;" + id + ";ERR;", 0) != 0) {
                            // Канал утратив синхронізацію. Не повторюємо запит;
                            // решту планових запитів позначаємо як невиконані.
                            int remaining = PROBES_PER_CLIENT - p;
                            unsent += remaining;
                            errors += remaining;
                            close_socket(sockets[i]);
                            break;
                        }
                    }
                }
                });
        }
    }
    catch (const std::exception& e) {
        {
            std::lock_guard<std::mutex> lock(startMtx);
            cancel = true;
        }
        startCv.notify_all();
        for (auto& w : workers) if (w.joinable()) w.join();
        for (auto& s : sockets) close_socket(s);
        std::cerr << "[BENCH] Cannot create workers: " << e.what() << '\n';
        return 1;
    }

    // Усі N клієнтів уже отримали HELLO; HELLO/QUIT не входять до RTT і T.
    auto benchStart = Clock::now();
    {
        std::lock_guard<std::mutex> lock(startMtx);
        start = true;
    }
    startCv.notify_all();
    for (auto& w : workers) w.join();
    auto benchEnd = Clock::now();
    int s = successes.load(), e = errors.load();
    double sec = std::chrono::duration<double>(benchEnd - benchStart).count();
    std::cout << std::fixed << std::setprecision(3)
        << "\n=== T7 BENCHMARK RESULTS (N = " << numClients << ") ===\n"
        << "  S / E       : " << s << " / " << e << '\n'
        << "  Unsent (part of E): " << unsent.load() << '\n'
        << "  Total time T: " << sec << " s\n"
        << "  Avg RTT     : ";
    if (s) std::cout << static_cast<double>(totalRttMicros.load()) / s / 1000.0 << " ms\n";
    else std::cout << "NA\n";
    std::cout << "  Throughput  : " << (sec > 0 ? s / sec : 0) << " req/s\n"
        << "=========================================\n";

    bool quitOK = true;
    // QUIT після завершення всіх робітників: сервер фіксує CPU/RAM на першому QUIT.
    for (int i = 0; i < numClients; ++i) {
        if (sockets[i] == INVALID_SOCKET) { quitOK = false; continue; }
        std::string cid = "L" + std::to_string(i + 1), response;
        if (!exchange(sockets[i], "REQ;999;" + cid + ";QUIT", response) || response != "RES;999;OK;BYE") {
            quitOK = false; std::cerr << "[BENCH] QUIT not confirmed for " << cid << '\n';
        }
        close_socket(sockets[i]);
    }
    return e == 0 && quitOK ? 0 : 1;
}

int main(int argc, char* argv[]) {
    int port = 50707, bench = 0;
    std::string cid = "A";
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (i + 1 >= argc) { std::cerr << "Missing argument\n"; return 1; }
        std::string value = argv[++i];
        if (arg == "--port" && parse_num(value, port) && port >= 1 && port <= 65535) {}
        else if (arg == "--id" && valid_id(value)) cid = value;
        else if (arg == "--bench" && parse_num(value, bench) && bench >= 1 && bench <= 10) {}
        else { std::cerr << "Usage: Client.exe [--port 50707] [--id A | --bench 1]\n"; return 1; }
    }
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) { std::cerr << "WSAStartup failed\n"; return 1; }
    int result = bench ? run_benchmark(port, bench) : run_interactive(port, cid);
    WSACleanup();
    return result;
}
