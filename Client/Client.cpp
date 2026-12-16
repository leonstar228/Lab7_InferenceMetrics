#define WIN32_LEAN_AND_MEAN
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

#pragma comment(lib, "Ws2_32.lib")

std::vector<std::string> split_ws(const std::string& s) {
    std::vector<std::string> parts;
    std::istringstream iss(s);
    std::string word;
    while (iss >> word) {
        parts.push_back(word);
    }
    return parts;
}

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

bool recv_line_tcp(SOCKET s, std::string& outLine) {
    outLine.clear();
    char ch = 0;
    while (true) {
        int n = recv(s, &ch, 1, 0);
        if (n <= 0) return false;
        if (ch == '\n') break;
        if (ch != '\r') outLine.push_back(ch);
        if (outLine.size() > 4096) return false;
    }
    return true;
}

SOCKET connect_to_server(int port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

// ============================================================================
// Режим 1: Інтерактивний клієнт (A, B, C)
// ============================================================================
int run_interactive(int port, const std::string& clientId) {
    std::cout << "[CLIENT " << clientId << "] PID = " << GetCurrentProcessId() << "\n";

    SOCKET sock = connect_to_server(port);
    if (sock == INVALID_SOCKET) {
        std::cerr << "[CLIENT " << clientId << "] Failed to connect to 127.0.0.1:" << port << "\n";
        return 1;
    }

    int reqCounter = 1;
    std::atomic<bool> running{ true };
    std::mutex printMtx;

    // Синхронізація очікування відповіді OK;BYE на команду QUIT
    std::mutex byeMtx;
    std::condition_variable byeCv;
    bool byeReceived = false;

    // 1. Обов'язкове привітання HELLO
    std::string helloCmd = "REQ;" + std::to_string(reqCounter++) + ";" + clientId + ";HELLO\n";
    if (!send_all_tcp(sock, helloCmd)) {
        std::cerr << "[CLIENT " << clientId << "] Failed to send HELLO\n";
        closesocket(sock);
        return 1;
    }

    std::string helloReply;
    if (!recv_line_tcp(sock, helloReply)) {
        std::cerr << "[CLIENT " << clientId << "] Server closed connection on HELLO\n";
        closesocket(sock);
        return 1;
    }
    std::cout << "<<< " << helloReply << "\n";
    if (helloReply.find(";OK;") == std::string::npos) {
        closesocket(sock);
        return 1;
    }

    // 2. Окремий потік для постійного читання відповідей RES та подій EVT;SLOW
    std::thread readerThread([&]() {
        std::string line;
        while (running) {
            if (!recv_line_tcp(sock, line)) {
                {
                    std::lock_guard<std::mutex> lock(byeMtx);
                    byeReceived = true;
                }
                byeCv.notify_all();

                if (running) {
                    std::lock_guard<std::mutex> lock(printMtx);
                    std::cout << "\n[CLIENT " << clientId << "] Server disconnected!\n";
                    running = false;
                }
                break;
            }

            {
                std::lock_guard<std::mutex> lock(printMtx);
                if (line.rfind("EVT;", 0) == 0) {
                    std::cout << "\n[ALERT PUSH] <<< " << line << "\n> " << std::flush;
                }
                else {
                    std::cout << "<<< " << line << "\n";
                    if (line.find(";OK;BYE") != std::string::npos) {
                        {
                            std::lock_guard<std::mutex> bLock(byeMtx);
                            byeReceived = true;
                        }
                        byeCv.notify_all();
                        break;
                    }
                    std::cout << "> " << std::flush;
                }
            }
        }
        });

    std::cout << "\nAvailable commands:\n"
        << "  PROBE <token>\n"
        << "  OBS <event_id> <M1|M2> <ms> <tokens> <OK|ERR>\n"
        << "  SUB_ALERT <M1|M2|ALL>\n"
        << "  STATS <M1|M2>\n"
        << "  RAW <raw_protocol_line>   (for T4 validation tests)\n"
        << "  QUIT\n\n> " << std::flush;

    std::string input;
    while (running && std::getline(std::cin, input)) {
        if (!running) break;
        if (input.empty()) {
            std::cout << "> " << std::flush;
            continue;
        }

        auto tokens = split_ws(input);
        if (tokens.empty()) continue;

        std::string wireMsg;
        int id = reqCounter++;

        if (tokens[0] == "RAW") {
            size_t spacePos = input.find(' ');
            wireMsg = (spacePos != std::string::npos) ? input.substr(spacePos + 1) : "";
        }
        else {
            std::ostringstream oss;
            oss << "REQ;" << id << ";" << clientId;
            for (const auto& t : tokens) {
                oss << ";" << t;
            }
            wireMsg = oss.str();
        }

        if (!send_all_tcp(sock, wireMsg + "\n")) {
            std::cerr << "[CLIENT " << clientId << "] Send failed.\n";
            running = false;
            break;
        }

        if (tokens[0] == "QUIT") {
            // Чекаємо підтвердження RES;<id>;OK;BYE від потоку читання замість Sleep
            std::unique_lock<std::mutex> lock(byeMtx);
            byeCv.wait_for(lock, std::chrono::seconds(2), [&]() { return byeReceived; });
            running = false;
            break;
        }
    }

    running = false;
    shutdown(sock, SD_BOTH);
    closesocket(sock);
    if (readerThread.joinable()) readerThread.join();
    return 0;
}

// ============================================================================
// Режим 2: Автоматичний тест навантаження T7 (--bench N)
// ============================================================================
int run_benchmark(int port, int numClients) {
    const int probesPerClient = 50;
    std::cout << "[BENCH] Starting T7 load test: N = " << numClients
        << " clients, " << probesPerClient << " PROBEs each...\n";

    std::vector<SOCKET> sockets(numClients, INVALID_SOCKET);
    for (int i = 0; i < numClients; ++i) {
        sockets[i] = connect_to_server(port);
        if (sockets[i] == INVALID_SOCKET) {
            std::cerr << "[BENCH] Failed to connect client L" << (i + 1) << "\n";
            return 1;
        }
        std::string cid = "L" + std::to_string(i + 1);
        send_all_tcp(sockets[i], "REQ;1;" + cid + ";HELLO\n");
        std::string rep;
        if (!recv_line_tcp(sockets[i], rep) || rep.find(";OK;") == std::string::npos) {
            std::cerr << "[BENCH] HELLO failed for " << cid << "\n";
            return 1;
        }
    }

    std::atomic<int> successCount{ 0 };
    std::atomic<int> errorCount{ 0 };
    std::atomic<long long> totalRttMicros{ 0 };
    std::atomic<bool> startFlag{ false };

    std::vector<std::thread> workers;
    for (int i = 0; i < numClients; ++i) {
        workers.emplace_back([&, i]() {
            SOCKET s = sockets[i];
            std::string cid = "L" + std::to_string(i + 1);
            while (!startFlag.load()) {
                std::this_thread::yield();
            }

            for (int p = 1; p <= probesPerClient; ++p) {
                int reqId = p + 1;
                std::string token = cid + "_t" + std::to_string(p);
                std::string msg = "REQ;" + std::to_string(reqId) + ";" + cid + ";PROBE;" + token + "\n";

                auto t0 = std::chrono::steady_clock::now();
                bool okSend = send_all_tcp(s, msg);
                std::string reply;
                bool okRecv = okSend && recv_line_tcp(s, reply);
                auto t1 = std::chrono::steady_clock::now();

                if (okRecv && reply == "RES;" + std::to_string(reqId) + ";OK;" + token) {
                    auto rttUs = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
                    totalRttMicros += rttUs;
                    successCount++;
                }
                else {
                    errorCount++;
                }
            }
            });
    }

    auto benchStart = std::chrono::steady_clock::now();
    startFlag = true;
    for (auto& w : workers) {
        w.join();
    }
    auto benchEnd = std::chrono::steady_clock::now();

    double totalSec = std::chrono::duration<double>(benchEnd - benchStart).count();
    int s = successCount.load();
    int e = errorCount.load();
    double avgRttMs = (s > 0) ? (static_cast<double>(totalRttMicros.load()) / s / 1000.0) : 0.0;
    double throughput = (totalSec > 0.0) ? (s / totalSec) : 0.0;

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "\n=== T7 BENCHMARK RESULTS (N = " << numClients << ") ===\n"
        << "  S / E       : " << s << " / " << e << "\n"
        << "  Total time T: " << totalSec << " s\n"
        << "  Avg RTT     : " << avgRttMs << " ms\n"
        << "  Throughput  : " << throughput << " req/s\n"
        << "=========================================\n\n";

    // Коректно закриваємо всі тестові сесії
    for (int i = 0; i < numClients; ++i) {
        std::string cid = "L" + std::to_string(i + 1);
        send_all_tcp(sockets[i], "REQ;999;" + cid + ";QUIT\n");
        std::string rep;
        recv_line_tcp(sockets[i], rep);
        shutdown(sockets[i], SD_BOTH);
        closesocket(sockets[i]);
    }
    return 0;
}

int main(int argc, char* argv[]) {
    int port = 50707;
    std::string clientId = "A";
    int benchClients = 0;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--port" && i + 1 < argc) {
            port = std::stoi(argv[++i]);
        }
        else if (arg == "--id" && i + 1 < argc) {
            clientId = argv[++i];
        }
        else if (arg == "--bench" && i + 1 < argc) {
            benchClients = std::stoi(argv[++i]);
        }
    }

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }

    int rc = (benchClients > 0)
        ? run_benchmark(port, benchClients)
        : run_interactive(port, clientId);

    WSACleanup();
    return rc;
}