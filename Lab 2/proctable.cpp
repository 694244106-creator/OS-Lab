/*
 * proctable - Process Status Viewer (Linux)
 *
 * อ่านข้อมูล process จาก /proc แล้วแสดงเป็นตาราง
 * คอลัมน์: PID, PPID, USER, STAT, %CPU, %MEM, VSZ, RSS, TIME+, COMMAND
 *
 * Build: g++ -std=c++17 -O2 -Wall -Wextra -o proctable proctable.cpp
 * Run  : ./proctable              # แสดงทุก process
 *        ./proctable -s cpu -r    # เรียงตาม CPU จากมากไปน้อย
 *        ./proctable -w 2         # รีเฟรชทุก 2 วินาที (กด Ctrl+C เพื่อหยุด)
 */

#include <dirent.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// โครงสร้างข้อมูล
// ---------------------------------------------------------------------------

enum Column {
    COL_PID,
    COL_PPID,
    COL_USER,
    COL_STAT,
    COL_CPU,
    COL_MEM,
    COL_VSZ,
    COL_RSS,
    COL_TIME,
    COL_COMMAND,
    COL_COUNT
};

const char* const kHeaders[COL_COUNT] = {
    "PID", "PPID", "USER", "STAT", "%CPU",
    "%MEM", "VSZ", "RSS", "TIME+", "COMMAND"};

struct ProcInfo {
    int pid = 0;
    int ppid = 0;
    uid_t uid = 0;
    char state = '?';

    unsigned long long utime = 0;      // clock ticks
    unsigned long long stime = 0;      // clock ticks
    unsigned long long starttime = 0;  // clock ticks since boot
    unsigned long long vsz = 0;        // bytes
    long long rssPages = 0;

    unsigned long long rssBytes = 0;
    double cpuPercent = 0.0;
    double memPercent = 0.0;

    std::string user;
    std::string comm;     // ชื่อจาก /proc/<pid>/stat
    std::string command;  // จาก /proc/<pid>/cmdline
};

struct SystemStats {
    long hz = 100;
    long pageSize = 4096;
    double uptime = 0.0;
    unsigned long long memTotalBytes = 0;
};

struct Options {
    std::string sortBy = "pid";
    bool reverse = false;
    long limit = -1;
    std::string user;
    double watch = 0.0;
    bool wide = false;
    bool help = false;
};

struct Layout {
    std::vector<int> cols;
    std::array<int, COL_COUNT> width{};
};

// ---------------------------------------------------------------------------
// ตัวช่วยทั่วไป
// ---------------------------------------------------------------------------

std::string toLower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::string trim(const std::string& text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

// นับความกว้างบนหน้าจอแบบง่าย (ถือว่า 1 code point = 1 ช่อง)
std::size_t displayWidth(const std::string& text) {
    std::size_t width = 0;
    for (unsigned char c : text) {
        if ((c & 0xC0) != 0x80) ++width;  // ไม่นับ continuation byte ของ UTF-8
    }
    return width;
}

// ตัดข้อความให้พอดีความกว้าง โดยไม่ตัดกลางตัวอักษร UTF-8
std::string truncateUtf8(const std::string& text, int width) {
    if (width <= 0) return "";
    if (static_cast<int>(displayWidth(text)) <= width) return text;

    const int limit = width - 1;  // เผื่อที่ให้ "..."
    std::string out;
    int used = 0;
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        std::size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > text.size()) break;
        if (used + 1 > limit) break;
        out.append(text, i, len);
        ++used;
        i += len;
    }
    return out + "...";
}

std::string padTo(const std::string& text, int width, bool alignRight) {
    const std::string clipped = truncateUtf8(text, width);
    const int fill = std::max(0, width - static_cast<int>(displayWidth(clipped)));
    if (alignRight) return std::string(fill, ' ') + clipped;
    return clipped + std::string(fill, ' ');
}

std::string repeat(const std::string& unit, int count) {
    std::string out;
    for (int i = 0; i < count; ++i) out += unit;
    return out;
}

std::string formatBytes(unsigned long long bytes) {
    static const char* const units[] = {"B", "K", "M", "G", "T", "P"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 5) {
        value /= 1024.0;
        ++unit;
    }
    char buffer[32];
    if (unit == 0) {
        std::snprintf(buffer, sizeof(buffer), "%.0fB", value);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%.1f%c", value, units[unit][0]);
    }
    return buffer;
}

std::string formatCpuTime(unsigned long long ticks, long hz) {
    const unsigned long long total = hz > 0 ? ticks / static_cast<unsigned long long>(hz) : 0;
    const unsigned long long days = total / 86400;
    const unsigned long long hours = (total % 86400) / 3600;
    const unsigned long long minutes = (total % 3600) / 60;
    const unsigned long long seconds = total % 60;

    char buffer[40];
    if (days > 0) {
        std::snprintf(buffer, sizeof(buffer), "%llu-%02llu:%02llu:%02llu",
                      days, hours, minutes, seconds);
    } else if (hours > 0) {
        std::snprintf(buffer, sizeof(buffer), "%02llu:%02llu:%02llu",
                      hours, minutes, seconds);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%02llu:%02llu", minutes, seconds);
    }
    return buffer;
}

std::string formatOneDecimal(double value) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << value;
    return out.str();
}

// ---------------------------------------------------------------------------
// อ่านข้อมูลจาก /proc
// ---------------------------------------------------------------------------

SystemStats loadSystemStats() {
    SystemStats stats;
    stats.hz = sysconf(_SC_CLK_TCK);
    if (stats.hz <= 0) stats.hz = 100;
    stats.pageSize = sysconf(_SC_PAGESIZE);
    if (stats.pageSize <= 0) stats.pageSize = 4096;

    std::ifstream uptimeFile("/proc/uptime");
    if (uptimeFile) uptimeFile >> stats.uptime;

    std::ifstream meminfo("/proc/meminfo");
    for (std::string line; std::getline(meminfo, line);) {
        if (line.rfind("MemTotal:", 0) == 0) {
            std::istringstream values(line.substr(9));
            unsigned long long kb = 0;
            if (values >> kb) stats.memTotalBytes = kb * 1024ULL;
            break;
        }
    }
    return stats;
}

std::map<uid_t, std::string>& userCache() {
    static std::map<uid_t, std::string> cache;
    return cache;
}

std::string userName(uid_t uid) {
    auto& cache = userCache();
    const auto found = cache.find(uid);
    if (found != cache.end()) return found->second;

    std::string name;
    struct passwd pwd {};
    struct passwd* result = nullptr;
    char buffer[4096];
    if (getpwuid_r(uid, &pwd, buffer, sizeof(buffer), &result) == 0 && result != nullptr) {
        name = pwd.pw_name;
    } else {
        name = std::to_string(static_cast<unsigned long>(uid));
    }
    cache[uid] = name;
    return name;
}

// อ่าน /proc/<pid>/stat
// รูปแบบ: pid (comm) state ppid ... utime stime ... starttime vsize rss ...
// comm อาจมีช่องว่างหรือวงเล็บ จึงหาวงเล็บปิดตัวสุดท้าย
bool readProcStat(const std::string& base, ProcInfo& info) {
    std::ifstream file(base + "/stat");
    std::string line;
    if (!std::getline(file, line)) return false;

    const auto open = line.find('(');
    const auto close = line.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close < open) return false;

    info.comm = line.substr(open + 1, close - open - 1);

    std::istringstream tail(line.substr(close + 1));
    std::vector<std::string> fields;
    for (std::string token; tail >> token;) fields.push_back(token);
    if (fields.size() < 22) return false;

    info.state = fields[0].empty() ? '?' : fields[0][0];
    info.ppid = static_cast<int>(std::strtol(fields[1].c_str(), nullptr, 10));
    info.utime = std::strtoull(fields[11].c_str(), nullptr, 10);
    info.stime = std::strtoull(fields[12].c_str(), nullptr, 10);
    info.starttime = std::strtoull(fields[19].c_str(), nullptr, 10);
    info.vsz = std::strtoull(fields[20].c_str(), nullptr, 10);
    info.rssPages = std::strtoll(fields[21].c_str(), nullptr, 10);
    return true;
}

// อ่าน command line จาก /proc/<pid>/cmdline (คั่นแต่ละ argument ด้วย '\0')
std::string readCommandLine(const std::string& base, const std::string& comm) {
    std::ifstream file(base + "/cmdline", std::ios::binary);
    std::ostringstream buffer;
    buffer << file.rdbuf();

    std::string command = buffer.str();
    for (char& c : command) {
        const unsigned char byte = static_cast<unsigned char>(c);
        if (byte < 0x20) c = ' ';
    }
    command = trim(command);
    if (command.empty()) {
        // kernel thread หรือ zombie มักไม่มี cmdline
        return comm.empty() ? "[unknown]" : "[" + comm + "]";
    }
    return command;
}

std::vector<ProcInfo> collectProcesses(const SystemStats& stats) {
    std::vector<ProcInfo> processes;

    DIR* proc = opendir("/proc");
    if (!proc) {
        std::perror("opendir /proc");
        return processes;
    }

    while (dirent* entry = readdir(proc)) {
        char* end = nullptr;
        const long pid = std::strtol(entry->d_name, &end, 10);
        if (end == entry->d_name || *end != '\0' || pid <= 0) continue;

        const std::string base = "/proc/" + std::string(entry->d_name);

        ProcInfo info;
        info.pid = static_cast<int>(pid);
        if (!readProcStat(base, info)) continue;

        struct stat fileStat {};
        if (stat(base.c_str(), &fileStat) == 0) {
            info.uid = fileStat.st_uid;
        }
        info.user = userName(info.uid);
        info.command = readCommandLine(base, info.comm);

        info.rssBytes = static_cast<unsigned long long>(std::max(0LL, info.rssPages)) *
                        static_cast<unsigned long long>(stats.pageSize);

        const double elapsed =
            stats.uptime - static_cast<double>(info.starttime) / static_cast<double>(stats.hz);
        if (elapsed > 0.001) {
            const double used =
                static_cast<double>(info.utime + info.stime) / static_cast<double>(stats.hz);
            info.cpuPercent = used / elapsed * 100.0;
        }

        if (stats.memTotalBytes > 0) {
            info.memPercent = static_cast<double>(info.rssBytes) /
                              static_cast<double>(stats.memTotalBytes) * 100.0;
        }

        processes.push_back(std::move(info));
    }
    closedir(proc);
    return processes;
}

// ---------------------------------------------------------------------------
// การเรียงลำดับ
// ---------------------------------------------------------------------------

bool compareProcesses(const ProcInfo& a, const ProcInfo& b, const std::string& key) {
    if (key == "cpu") {
        if (a.cpuPercent != b.cpuPercent) return a.cpuPercent < b.cpuPercent;
    } else if (key == "mem") {
        if (a.memPercent != b.memPercent) return a.memPercent < b.memPercent;
    } else if (key == "rss") {
        if (a.rssBytes != b.rssBytes) return a.rssBytes < b.rssBytes;
    } else if (key == "time") {
        const unsigned long long at = a.utime + a.stime;
        const unsigned long long bt = b.utime + b.stime;
        if (at != bt) return at < bt;
    } else if (key == "ppid") {
        if (a.ppid != b.ppid) return a.ppid < b.ppid;
    } else if (key == "user") {
        const int result = a.user.compare(b.user);
        if (result != 0) return result < 0;
    } else if (key == "stat") {
        if (a.state != b.state) return a.state < b.state;
    } else if (key == "name") {
        const int result = toLower(a.command).compare(toLower(b.command));
        if (result != 0) return result < 0;
    }
    return a.pid < b.pid;  // tie-breaker / default
}

// ---------------------------------------------------------------------------
// สร้างตาราง
// ---------------------------------------------------------------------------

int terminalWidth() {
    struct winsize size {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0) {
        return static_cast<int>(size.ws_col);
    }
    if (const char* columns = std::getenv("COLUMNS")) {
        const int value = std::atoi(columns);
        if (value > 0) return value;
    }
    return 80;
}

std::vector<std::array<std::string, COL_COUNT>> buildRows(
    const std::vector<ProcInfo>& processes, const SystemStats& stats) {
    std::vector<std::array<std::string, COL_COUNT>> rows;
    rows.reserve(processes.size());

    for (const ProcInfo& p : processes) {
        std::array<std::string, COL_COUNT> row;
        row[COL_PID] = std::to_string(p.pid);
        row[COL_PPID] = std::to_string(p.ppid);
        row[COL_USER] = p.user;
        row[COL_STAT] = std::string(1, p.state);
        row[COL_CPU] = formatOneDecimal(p.cpuPercent);
        row[COL_MEM] = formatOneDecimal(p.memPercent);
        row[COL_VSZ] = formatBytes(p.vsz);
        row[COL_RSS] = formatBytes(p.rssBytes);
        row[COL_TIME] = formatCpuTime(p.utime + p.stime, stats.hz);
        row[COL_COMMAND] = p.command;
        rows.push_back(std::move(row));
    }
    return rows;
}

Layout buildLayout(const std::vector<std::array<std::string, COL_COUNT>>& rows, bool wide) {
    Layout layout;
    for (int col = 0; col < COL_COUNT; ++col) {
        layout.width[col] = static_cast<int>(displayWidth(kHeaders[col]));
    }
    for (const auto& row : rows) {
        for (int col = 0; col < COL_COUNT; ++col) {
            layout.width[col] = std::max(layout.width[col],
                                         static_cast<int>(displayWidth(row[col])));
        }
    }

    // จำกัดความกว้าง USER และ COMMAND ไม่ให้ยาวเกินจำเป็น
    layout.width[COL_USER] = std::min(layout.width[COL_USER], 12);
    layout.width[COL_COMMAND] = std::min(layout.width[COL_COMMAND], 400);

    for (int col = 0; col < COL_COUNT; ++col) layout.cols.push_back(col);

    const bool isTty = isatty(STDOUT_FILENO) != 0;
    if (!isTty) {
        return layout;  // เมื่อ pipe ไปไฟล์ ให้แสดง command เต็ม
    }

    const int term = terminalWidth();

    auto totalWidth = [&layout](int commandWidth) {
        int total = 0;
        for (int col : layout.cols) {
            total += (col == COL_COMMAND ? commandWidth : layout.width[col]);
        }
        return total + static_cast<int>(layout.cols.size()) * 3 + 1;
    };

    if (wide) {
        layout.width[COL_COMMAND] = std::max(24, term - totalWidth(0));
        return layout;
    }

    // จอแคบ: ตัดคอลัมน์ที่มีความสำคัญรองลงมาก่อน
    const int droppable[] = {COL_VSZ, COL_MEM, COL_PPID, COL_USER};
    for (int drop : droppable) {
        if (totalWidth(16) <= term) break;
        const auto it = std::find(layout.cols.begin(), layout.cols.end(), drop);
        if (it != layout.cols.end()) layout.cols.erase(it);
    }

    const int commandWidth = std::max(12, term - totalWidth(0));
    layout.width[COL_COMMAND] = commandWidth;
    return layout;
}

bool isNumericColumn(int col) {
    return col != COL_USER && col != COL_STAT && col != COL_COMMAND;
}

void printTable(const Layout& layout,
                const std::vector<std::array<std::string, COL_COUNT>>& rows) {
    auto border = [&layout](const char* left, const char* middle, const char* right) {
        std::string line = left;
        for (std::size_t i = 0; i < layout.cols.size(); ++i) {
            line += repeat("─", layout.width[layout.cols[i]] + 2);
            line += (i + 1 < layout.cols.size()) ? middle : right;
        }
        std::cout << line << '\n';
    };

    border("┌", "┬", "┐");

    std::cout << "│";
    for (int col : layout.cols) {
        std::cout << ' ' << padTo(kHeaders[col], layout.width[col], isNumericColumn(col)) << " │";
    }
    std::cout << '\n';

    border("├", "┼", "┤");

    for (const auto& row : rows) {
        std::cout << "│";
        for (int col : layout.cols) {
            std::cout << ' ' << padTo(row[col], layout.width[col], isNumericColumn(col)) << " │";
        }
        std::cout << '\n';
    }

    border("└", "┴", "┘");
}

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------

void printHelp() {
    std::cout <<
        "Usage: proctable [options]\n"
        "\n"
        "Show Linux process information as a table (data read from /proc).\n"
        "\n"
        "Options:\n"
        "  -s, --sort KEY    Sort by: pid, ppid, user, stat, cpu, mem, rss,\n"
        "                    time, name (default: pid)\n"
        "  -r, --reverse     Reverse the sort order\n"
        "  -n, --limit N     Show only the first N processes after sorting\n"
        "  -u, --user NAME   Show only processes owned by user NAME\n"
        "  -w, --watch [SEC] Refresh every SEC seconds (default: 2)\n"
        "  -W, --wide        Always show all columns\n"
        "  -h, --help        Show this help\n"
        "\n"
        "Columns:\n"
        "  PID      process id           PPID    parent process id\n"
        "  USER     owner                STAT    R=running S=sleeping D=disk sleep\n"
        "                                         T=stopped Z=zombie I=idle\n"
        "  %CPU     CPU time / elapsed   %MEM    resident memory / total memory\n"
        "  VSZ      virtual memory       RSS     resident set size\n"
        "  TIME+    total CPU time       COMMAND command line\n"
        "\n"
        "%CPU is the average over the process lifetime, not an instantaneous value.\n";
}

bool parseArgs(int argc, char** argv, Options& options) {
    auto fail = [](const std::string& message) {
        std::cerr << "proctable: " << message << '\n'
                  << "Try 'proctable --help' for more information.\n";
        return false;
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto value = [&](const char* name) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "proctable: missing value for " << name << '\n';
                std::exit(2);
            }
            return argv[++i];
        };

        if (arg == "-h" || arg == "--help") {
            options.help = true;
        } else if (arg == "-r" || arg == "--reverse") {
            options.reverse = true;
        } else if (arg == "-W" || arg == "--wide") {
            options.wide = true;
        } else if (arg == "-s" || arg == "--sort") {
            options.sortBy = toLower(value("--sort"));
        } else if (arg.rfind("--sort=", 0) == 0) {
            options.sortBy = toLower(arg.substr(7));
        } else if (arg == "-n" || arg == "--limit") {
            const std::string text = value("--limit");
            char* end = nullptr;
            const long parsed = std::strtol(text.c_str(), &end, 10);
            if (end == text.c_str() || *end != '\0' || parsed < 0) {
                return fail("invalid limit: " + text);
            }
            options.limit = parsed;
        } else if (arg.rfind("--limit=", 0) == 0) {
            const std::string text = arg.substr(8);
            char* end = nullptr;
            const long parsed = std::strtol(text.c_str(), &end, 10);
            if (end == text.c_str() || *end != '\0' || parsed < 0) {
                return fail("invalid limit: " + text);
            }
            options.limit = parsed;
        } else if (arg == "-u" || arg == "--user") {
            options.user = value("--user");
        } else if (arg.rfind("--user=", 0) == 0) {
            options.user = arg.substr(7);
        } else if (arg == "-w" || arg == "--watch") {
            options.watch = 2.0;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                const std::string text = argv[++i];
                char* end = nullptr;
                const double parsed = std::strtod(text.c_str(), &end);
                if (end == text.c_str() || *end != '\0' || parsed <= 0.0) {
                    return fail("invalid watch interval: " + text);
                }
                options.watch = parsed;
            }
        } else if (arg.rfind("--watch=", 0) == 0) {
            const std::string text = arg.substr(8);
            char* end = nullptr;
            const double parsed = std::strtod(text.c_str(), &end);
            if (end == text.c_str() || *end != '\0' || parsed <= 0.0) {
                return fail("invalid watch interval: " + text);
            }
            options.watch = parsed;
        } else {
            return fail("unknown option: " + arg);
        }
    }

    static const std::vector<std::string> keys = {
        "pid", "ppid", "user", "stat", "cpu", "mem", "rss", "time", "name"};
    if (std::find(keys.begin(), keys.end(), options.sortBy) == keys.end()) {
        return fail("unknown sort key: " + options.sortBy);
    }
    return true;
}

// ---------------------------------------------------------------------------
// แสดงผลหนึ่งครั้ง
// ---------------------------------------------------------------------------

void report(const Options& options, bool filterUser, uid_t filterUid) {
    const SystemStats stats = loadSystemStats();
    std::vector<ProcInfo> processes = collectProcesses(stats);

    if (filterUser) {
        processes.erase(
            std::remove_if(processes.begin(), processes.end(),
                           [filterUid](const ProcInfo& p) { return p.uid != filterUid; }),
            processes.end());
    }

    std::sort(processes.begin(), processes.end(),
              [&options](const ProcInfo& a, const ProcInfo& b) {
                  return options.reverse
                             ? compareProcesses(b, a, options.sortBy)
                             : compareProcesses(a, b, options.sortBy);
              });

    if (options.limit > 0 &&
        static_cast<std::size_t>(options.limit) < processes.size()) {
        processes.resize(static_cast<std::size_t>(options.limit));
    }

    std::time_t now = std::time(nullptr);
    std::tm local {};
    localtime_r(&now, &local);
    char timestamp[32];
    std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &local);

    std::cout << "Process Status  " << timestamp
              << "  (sort: " << options.sortBy
              << (options.reverse ? ", reverse" : "") << ")\n\n";

    if (processes.empty()) {
        std::cout << "No matching processes.\n";
        return;
    }

    const auto rows = buildRows(processes, stats);
    const Layout layout = buildLayout(rows, options.wide);
    printTable(layout, rows);

    std::size_t running = 0;
    std::size_t sleeping = 0;
    std::size_t zombies = 0;
    for (const ProcInfo& p : processes) {
        if (p.state == 'R') ++running;
        else if (p.state == 'Z') ++zombies;
        else if (p.state == 'S' || p.state == 'I' || p.state == 'D') ++sleeping;
    }

    std::cout << "\nTotal " << processes.size() << " process(es): "
              << running << " running, "
              << sleeping << " sleeping, "
              << zombies << " zombie(s)\n";

    const bool statVisible =
        std::find(layout.cols.begin(), layout.cols.end(), COL_STAT) != layout.cols.end();
    if (statVisible) {
        std::cout << "State key: R=running S=sleeping D=disk sleep "
                     "T=stopped Z=zombie I=idle\n";
    }
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parseArgs(argc, argv, options)) return 2;

    if (options.help) {
        printHelp();
        return 0;
    }

    bool filterUser = false;
    uid_t filterUid = 0;
    if (!options.user.empty()) {
        struct passwd* pwd = getpwnam(options.user.c_str());
        if (pwd != nullptr) {
            filterUid = pwd->pw_uid;
            filterUser = true;
        } else {
            char* end = nullptr;
            const long numeric = std::strtol(options.user.c_str(), &end, 10);
            if (end != options.user.c_str() && *end == '\0' && numeric >= 0) {
                filterUid = static_cast<uid_t>(numeric);
                filterUser = true;
            } else {
                std::cerr << "proctable: unknown user: " << options.user << '\n';
                return 2;
            }
        }
    }

    if (options.watch > 0.0) {
        const auto interval = std::chrono::milliseconds(
            static_cast<long>(options.watch * 1000.0));
        while (true) {
            std::cout << "\033[H\033[2J";  // clear screen + home cursor
            report(options, filterUser, filterUid);
            std::cout << "\nPress Ctrl+C to quit. "
                      << "Refreshing every " << options.watch << "s.\n";
            std::cout.flush();
            std::this_thread::sleep_for(interval);
        }
    }

    report(options, filterUser, filterUid);
    return 0;
}
