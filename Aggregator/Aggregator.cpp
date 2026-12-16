#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <chrono>
#include <iomanip>
#include <windows.h>

struct ModelStats {
    long long total = 0;
    long long ok = 0;
    long long err = 0;
    long long sumOkMs = 0;
    long long sumOkTokens = 0;
};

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

void save_final_csv(const std::unordered_map<std::string, ModelStats>& statsMap) {
    std::ofstream out("inference_metrics.csv", std::ios::out | std::ios::trunc);
    if (!out.is_open()) return;

    out << "model,total,ok,err,mean_ms,tokens\n";
    for (const auto& modelName : { "M1", "M2" }) {
        auto it = statsMap.find(modelName);
        if (it == statsMap.end() || it->second.total == 0) {
            out << modelName << ",0,0,0,NA,0\n";
        }
        else {
            const auto& st = it->second;
            std::string meanStr = (st.ok > 0) ? std::to_string(st.sumOkMs / st.ok) : "NA";
            out << modelName << "," << st.total << "," << st.ok << ","
                << st.err << "," << meanStr << "," << st.sumOkTokens << "\n";
        }
    }
    out.flush();
}

int main() {
    // Вимикаємо синхронізацію зі stdio для швидшої роботи з pipe
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);

    DWORD myPid = GetCurrentProcessId();
    std::ofstream logFile("aggregator_journal.csv", std::ios::out | std::ios::trunc);
    if (logFile.is_open()) {
        logFile << "time,pid,role,client_id,id_or_event,operation,result\n";
        logFile.flush();
    }

    auto write_log = [&](const std::string& objId, const std::string& op, const std::string& res) {
        if (logFile.is_open()) {
            logFile << current_timestamp() << "," << myPid << ",AGGREGATOR,-,"
                << objId << "," << op << "," << res << "\n";
            logFile.flush();
        }
        };

    std::unordered_set<std::string> seenEventIds;
    std::unordered_map<std::string, ModelStats> stats;
    stats["M1"] = ModelStats{};
    stats["M2"] = ModelStats{};

    std::string line;
    // Читаємо команди від сервера доти, доки сервер не закриє канал (EOF)
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) continue;

        auto parts = split(line, ';');

        // 1. CMD;PROBE;<token>
        if (parts.size() == 3 && parts[0] == "CMD" && parts[1] == "PROBE") {
            std::cout << "ACK;PROBE;" << parts[2] << std::endl; // std::endl робить обов'язковий flush!
            write_log("-", "PROBE", "OK");
        }
        // 2. CMD;OBS;<event_id>;<model>;<ms>;<tokens>;<status>
        else if (parts.size() == 7 && parts[0] == "CMD" && parts[1] == "OBS") {
            const std::string& eventId = parts[2];
            const std::string& model = parts[3];
            int ms = std::stoi(parts[4]);
            int tokens = std::stoi(parts[5]);
            const std::string& status = parts[6];

            if (seenEventIds.count(eventId)) {
                std::cout << "ACK;OBS;ERR;DUPLICATE" << std::endl;
                write_log(eventId, "OBS", "ERR;DUPLICATE");
                continue;
            }

            seenEventIds.insert(eventId);
            auto& st = stats[model];
            st.total++;

            bool isSlow = false;
            if (status == "OK") {
                st.ok++;
                st.sumOkMs += ms;
                st.sumOkTokens += tokens;
                if (ms >= 300) {
                    isSlow = true;
                }
            }
            else {
                st.err++;
            }

            // Оновлюємо підсумковий CSV після кожної зміни
            save_final_csv(stats);

            if (isSlow) {
                std::cout << "ACK;OBS;OK;SLOW" << std::endl;
                write_log(eventId, "OBS", "OK;SLOW");
            }
            else {
                std::cout << "ACK;OBS;OK;NORMAL" << std::endl;
                write_log(eventId, "OBS", "OK;NORMAL");
            }
        }
        // 3. CMD;STATS;<model>
        else if (parts.size() == 3 && parts[0] == "CMD" && parts[1] == "STATS") {
            const std::string& model = parts[2];
            const auto& st = stats[model];
            std::string meanStr = (st.ok > 0) ? std::to_string(st.sumOkMs / st.ok) : "NA";

            std::ostringstream res;
            res << "ACK;STATS;total=" << st.total
                << ",ok=" << st.ok
                << ",err=" << st.err
                << ",mean_ms=" << meanStr
                << ",tokens=" << st.sumOkTokens;

            std::cout << res.str() << std::endl;
            write_log(model, "STATS", "OK");
        }
        else {
            std::cout << "ACK;ERR;BAD_CMD" << std::endl;
        }
    }

    save_final_csv(stats);
    write_log("-", "SHUTDOWN", "SAVED_CSV");
    return 0;
}