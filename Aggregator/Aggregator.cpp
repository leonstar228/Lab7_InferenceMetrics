#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <chrono>
#include <iomanip>
#include <ctime>
#include <cstdio>
#include <algorithm>

constexpr size_t MAX_OBSERVATIONS = 10000;

struct ModelStats {
    long long total = 0, ok = 0, err = 0, sumOkMs = 0, sumOkTokens = 0;
};

std::string current_timestamp() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    auto t = system_clock::to_time_t(now);
    std::tm tm{};
    localtime_s(&tm, &t);
    std::ostringstream out;
    out << std::put_time(&tm, "%Y-%m-%d %H:%M:%S") << "." << std::setfill('0')
        << std::setw(3) << ms.count();
    return out.str();
}

std::string csv(const std::string& s) {
    if (s.find_first_of(",\"\r\n") == std::string::npos) return s;
    std::string result = "\"";
    for (char c : s) { if (c == '"') result += '"'; result += c; }
    return result + "\"";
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

bool parse_number(const std::string& s, int& n) {
    if (s.empty()) return false;
    n = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        n = n * 10 + (c - '0');
        if (n > 100000) return false;
    }
    return true;
}

std::string mean(const ModelStats& st) {
    return st.ok ? std::to_string(st.sumOkMs / st.ok) : "NA";
}

// Запис у тимчасовий файл: за помилки старий CSV не замінюється.
bool save_final_csv(const std::unordered_map<std::string, ModelStats>& stats) {
    const char* tmp = "inference_metrics.csv.tmp";
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) return false;
    out << "model,total,ok,err,mean_ms,tokens\n";
    for (const auto& model : { "M1", "M2" }) {
        const auto& st = stats.at(model);
        out << model << ',' << st.total << ',' << st.ok << ',' << st.err << ','
            << mean(st) << ',' << st.sumOkTokens << '\n';
    }
    out.close();
    if (!out || !MoveFileExA(tmp, "inference_metrics.csv", MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::remove(tmp);
        return false;
    }
    return true;
}

int main() {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    DWORD myPid = GetCurrentProcessId();
    std::ofstream logFile("aggregator_journal.csv", std::ios::trunc);
    logFile << "time,pid,role,client_id,id_or_event,operation,result\n";
    logFile.flush();
    if (!logFile) {
        std::cerr << "[AGGREGATOR] Cannot create journal\n";
        return 1;
    }

    auto log = [&](const std::string& id, const std::string& op, const std::string& result) {
        logFile << current_timestamp() << ',' << myPid << ",AGGREGATOR,-,"
            << csv(id) << ',' << csv(op) << ',' << csv(result) << '\n';
        logFile.flush();
        if (!logFile) std::cerr << "[AGGREGATOR] Journal write failed\n";
        return bool(logFile);
        };
    std::unordered_set<std::string> seen;
    std::unordered_map<std::string, ModelStats> stats{ {"M1", {}}, {"M2", {}} };
    if (!save_final_csv(stats)) {
        std::cerr << "[AGGREGATOR] Cannot create inference_metrics.csv\n";
        return 1;
    }

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > 511 || std::any_of(line.begin(), line.end(), [](unsigned char c) { return c < 32 || c == 127; })) {
            std::cout << "ACK;ERR;BAD_CMD" << std::endl;
            continue;
        }
        auto parts = split(line);
        if (parts.size() == 3 && parts[0] == "CMD" && parts[1] == "PROBE" && !parts[2].empty()) {
            if (!log(parts[2], "PROBE", "OK")) {
                std::cout << "ACK;ERR;HELPER_ERROR" << std::endl;
            }
            else {
                std::cout << "ACK;PROBE;" << parts[2] << std::endl;
            }
        }
        else if (parts.size() == 7 && parts[0] == "CMD" && parts[1] == "OBS") {
            const auto& id = parts[2];
            const auto& model = parts[3];
            int ms = 0, tokens = 0;
            const auto& status = parts[6];
            if (id.empty() || !stats.count(model) || !parse_number(parts[4], ms) || ms < 1 ||
                !parse_number(parts[5], tokens) || (status != "OK" && status != "ERR")) {
                log(id, "OBS", "ERR;BAD_REQUEST");
                std::cout << "ACK;OBS;ERR;BAD_REQUEST" << std::endl;
                continue;
            }
            if (seen.count(id)) {
                log(id, "OBS", "ERR;DUPLICATE");
                std::cout << "ACK;OBS;ERR;DUPLICATE" << std::endl;
                continue;
            }
            if (seen.size() >= MAX_OBSERVATIONS) {
                log(id, "OBS", "ERR;BUSY");
                std::cout << "ACK;OBS;ERR;BUSY" << std::endl;
                continue;
            }

            // Лише Aggregator змінює статистику. Не підтверджуємо зміни,
            // якщо підсумковий файл не вдалося записати.
            auto next = stats;
            auto& st = next.at(model);
            ++st.total;
            bool slow = status == "OK" && ms >= 300;
            if (status == "OK") {
                ++st.ok;
                st.sumOkMs += ms;
                st.sumOkTokens += tokens;
            }
            else {
                ++st.err;
            }
            if (!save_final_csv(next)) {
                log(id, "OBS", "ERR;HELPER_ERROR");
                std::cout << "ACK;OBS;ERR;HELPER_ERROR" << std::endl;
                continue;
            }
            stats.swap(next);
            seen.insert(id);
            // Якщо журнал відмовив після запису CSV, результат може бути
            // вже застосований. Завершуємо помічника, щоб не підтвердити його.
            if (!log(id, "OBS", slow ? "OK;SLOW" : "OK;NORMAL")) return 1;
            if (slow && !log(id, "SLOW", model + ";" + std::to_string(ms))) return 1;
            std::cout << "ACK;OBS;OK;" << (slow ? "SLOW" : "NORMAL") << std::endl;
        }
        else if (parts.size() == 3 && parts[0] == "CMD" && parts[1] == "STATS" && stats.count(parts[2])) {
            const auto& st = stats.at(parts[2]);
            if (!log(parts[2], "STATS", "OK")) return 1;
            std::cout << "ACK;STATS;total=" << st.total << ",ok=" << st.ok
                << ",err=" << st.err << ",mean_ms=" << mean(st)
                << ",tokens=" << st.sumOkTokens << std::endl;
        }
        else {
            log("-", "INVALID_CMD", "ERR;BAD_REQUEST");
            std::cout << "ACK;ERR;BAD_CMD" << std::endl;
        }
        if (!std::cout) return 1;
    }
    log("-", "SHUTDOWN", "SAVED_CSV");
    return std::cin.eof() ? 0 : 1;
}
