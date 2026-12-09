// ---------------------------------------------------------------------------
// taskcli.cpp - a keyboard-driven task manager with sqlite-style tables
//
// The task manager GUI (task_manager_gui.cpp) stores its tasks in a small
// binary tasks.dat.  This program reads and writes exactly the same format,
// so the GUI and taskcli can share one file:
//
//     size_t count;            // number of tasks
//     int    nextId;           // id to hand out for the next task
//     bool   hasNotes;         // notes were added to the format
//     repeat count times:
//         int    id;
//         bool   completed;
//         time_t createdTime;
//         time_t completedTime;
//         size_t descriptionLength; char description[descriptionLength];
//         size_t notesLength;       char notes[notesLength];
//
// The table is rendered like the sqlite3 shell's ".mode column" output
// (header, dashed rule, aligned cells).  The interaction follows the GUI:
//
//     i            create a task (input line, Enter adds)
//     up/down      move the selection
//     f            all tasks: open, done and delayed; left/right sort by time
//     l            open tasks only: d completes, t delays
//     b            in the all view: move a task back to open
//     delete       delete selected       enter    edit notes (Esc back)
//     q            quit
//
// A delayed task is stored as completed without a completion time, so the
// GUI still reads and writes tasks.dat and the parked state survives a GUI
// save (the GUI shows it as checked with a blank finish time).
//
// Build:
//     g++ -std=c++17 -O2 -static -o taskcli.exe taskcli.cpp
//
// Usage and the key reference are in TASKCLI.md.
// ---------------------------------------------------------------------------

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <fcntl.h>
#  include <io.h>
#  define TASKCLI_ISATTY _isatty
#  define TASKCLI_FILENO _fileno
#else
#  include <poll.h>
#  include <sys/ioctl.h>
#  include <termios.h>
#  include <unistd.h>
#  define TASKCLI_ISATTY isatty
#  define TASKCLI_FILENO fileno
#endif

static_assert(sizeof(size_t) == 8, "tasks.dat stores 64-bit size_t lengths");
static_assert(sizeof(time_t) == 8, "tasks.dat stores 64-bit time_t values");
static_assert(sizeof(int) == 4, "tasks.dat stores 32-bit int ids");
static_assert(sizeof(bool) == 1, "tasks.dat stores one-byte bools");

static const char* const kVersion = "2.0";

// ===========================================================================
// Text helpers
// ===========================================================================

static std::string trim(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

static std::string lowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

[[maybe_unused]] static bool isValidUtf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        int extra = 0;
        if (c < 0x80) {
            ++i;
            continue;
        }
        if ((c & 0xE0) == 0xC0) {
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
        } else {
            return false;
        }
        if (i + static_cast<size_t>(extra) >= s.size()) return false;
        for (int k = 1; k <= extra; ++k) {
            if ((static_cast<unsigned char>(s[i + static_cast<size_t>(k)]) & 0xC0) != 0x80) {
                return false;
            }
        }
        i += static_cast<size_t>(extra) + 1;
    }
    return true;
}

#if defined(_WIN32)
// Windows hands main() ANSI (code page) bytes, while tasks.dat stores UTF-8
// (FLTK hands the GUI UTF-8).  Convert arguments that are not already UTF-8.
static std::string commandLineToUtf8(const std::string& raw) {
    if (isValidUtf8(raw)) return raw;
    int wideLength = MultiByteToWideChar(CP_ACP, 0, raw.c_str(),
                                         static_cast<int>(raw.size()), nullptr, 0);
    if (wideLength <= 0) return raw;
    std::wstring wide(static_cast<size_t>(wideLength), L'\0');
    MultiByteToWideChar(CP_ACP, 0, raw.c_str(), static_cast<int>(raw.size()), &wide[0],
                        wideLength);
    int utf8Length = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), wideLength, nullptr, 0,
                                         nullptr, nullptr);
    if (utf8Length <= 0) return raw;
    std::string out(static_cast<size_t>(utf8Length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), wideLength, &out[0], utf8Length, nullptr,
                        nullptr);
    return out;
}
#endif

// ===========================================================================
// UTF-8 helpers: width, truncation, cursor movement
// ===========================================================================

namespace utf8 {

// Decodes one code point.  Invalid bytes are returned as single-byte values
// so malformed input never traps the shell in a loop.
static void decode(const std::string& s, size_t& i, unsigned& cp) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        cp = c;
        ++i;
        return;
    }
    int extra = 0;
    unsigned value = 0;
    if ((c & 0xE0) == 0xC0) {
        extra = 1;
        value = c & 0x1Fu;
    } else if ((c & 0xF0) == 0xE0) {
        extra = 2;
        value = c & 0x0Fu;
    } else if ((c & 0xF8) == 0xF0) {
        extra = 3;
        value = c & 0x07u;
    } else {
        cp = c;
        ++i;
        return;
    }
    size_t j = i + 1;
    for (int k = 0; k < extra; ++k) {
        if (j >= s.size()) {
            cp = c;
            ++i;
            return;
        }
        unsigned char cc = static_cast<unsigned char>(s[j]);
        if ((cc & 0xC0) != 0x80) {
            cp = c;
            ++i;
            return;
        }
        value = (value << 6) | (cc & 0x3Fu);
        ++j;
    }
    cp = value;
    i = j;
}

// East Asian wide characters occupy two terminal cells.
static bool isWide(unsigned cp) {
    return (cp >= 0x1100 && cp <= 0x115F) ||
           (cp >= 0x2E80 && cp <= 0x303E) ||
           (cp >= 0x3041 && cp <= 0x33FF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0xA000 && cp <= 0xA4CF) ||
           (cp >= 0xAC00 && cp <= 0xD7A3) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0xFE30 && cp <= 0xFE4F) ||
           (cp >= 0xFF00 && cp <= 0xFF60) ||
           (cp >= 0xFFE0 && cp <= 0xFFE6) ||
           (cp >= 0x20000 && cp <= 0x3FFFD);
}

static size_t displayWidth(const std::string& s) {
    size_t i = 0;
    size_t width = 0;
    while (i < s.size()) {
        unsigned cp = 0;
        decode(s, i, cp);
        width += isWide(cp) ? 2 : 1;
    }
    return width;
}

static size_t charLength(const std::string& s, size_t i) {
    size_t j = i;
    unsigned cp = 0;
    decode(s, j, cp);
    return j - i;
}

static int charWidth(const std::string& s, size_t i) {
    unsigned cp = 0;
    size_t j = i;
    decode(s, j, cp);
    return isWide(cp) ? 2 : 1;
}

// Byte offset of the code point before `i`.
static size_t previousBoundary(const std::string& s, size_t i) {
    if (i == 0) return 0;
    size_t j = i - 1;
    while (j > 0 && (static_cast<unsigned char>(s[j]) & 0xC0) == 0x80) --j;
    return j;
}

// Byte offset of the code point after `i`.
static size_t nextBoundary(const std::string& s, size_t i) {
    if (i >= s.size()) return s.size();
    return std::min(s.size(), i + charLength(s, i));
}

// Truncates to at most maxWidth terminal cells, appending `ellipsis`.
static std::string truncateToWidth(const std::string& s, int maxWidth, const char* ellipsis) {
    if (maxWidth <= 0) return std::string();
    if (displayWidth(s) <= static_cast<size_t>(maxWidth)) return s;
    size_t ellipsisWidth = std::strlen(ellipsis);
    size_t target = static_cast<size_t>(maxWidth) > ellipsisWidth
                        ? static_cast<size_t>(maxWidth) - ellipsisWidth
                        : 0;
    std::string out;
    size_t i = 0;
    size_t width = 0;
    while (i < s.size()) {
        size_t start = i;
        int w = charWidth(s, i);
        i = nextBoundary(s, i);
        if (width + static_cast<size_t>(w) > target) break;
        out.append(s, start, i - start);
        width += static_cast<size_t>(w);
    }
    out += ellipsis;
    return out;
}

static std::string fitToWidth(const std::string& text, int width) {
    if (width <= 0) return std::string();
    return truncateToWidth(text, width, "..");
}

static std::string padToWidth(const std::string& text, int width) {
    std::string out = fitToWidth(text, width);
    size_t current = displayWidth(out);
    if (current < static_cast<size_t>(width)) out.append(static_cast<size_t>(width) - current, ' ');
    return out;
}

static std::string padLeft(const std::string& text, int width) {
    std::string out = fitToWidth(text, width);
    size_t current = displayWidth(out);
    if (current < static_cast<size_t>(width)) {
        out.insert(0, static_cast<size_t>(width) - current, ' ');
    }
    return out;
}

// Keeps table rows on one line: control characters become visible escapes.
static std::string escapeForTable(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out += c; break;
        }
    }
    return out;
}

}  // namespace utf8

using utf8::fitToWidth;
using utf8::padLeft;
using utf8::padToWidth;

// ===========================================================================
// Time helpers (same presentation as the GUI)
// ===========================================================================

static std::string formatTime(time_t t) {
    if (t == 0) return std::string();
    struct tm tmv;
    std::memset(&tmv, 0, sizeof tmv);
#if defined(_WIN32)
    if (localtime_s(&tmv, &t) != 0) return std::string();
#else
    if (localtime_r(&t, &tmv) == nullptr) return std::string();
#endif
    char buf[64];
    if (std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tmv) == 0) return std::string();
    return std::string(buf);
}

// ===========================================================================
// Task model and binary store (byte-compatible with task_manager_gui.cpp)
// ===========================================================================

struct Task {
    int id = 0;
    std::string description;
    bool completed = false;
    time_t createdTime = 0;
    time_t completedTime = 0;
    std::string notes;
};

// Three user-visible states.  A delayed task is stored as "completed without
// a completion time", which keeps tasks.dat readable by task_manager_gui.cpp
// and lets the state survive the GUI rewriting the file (the GUI shows it as
// a checked task with an empty finish time).
enum class TaskState { Open, Done, Delayed };

static TaskState stateOf(const Task& task) {
    if (!task.completed) return TaskState::Open;
    if (task.completedTime == 0) return TaskState::Delayed;
    return TaskState::Done;
}

static std::string statusText(TaskState state) {
    switch (state) {
        case TaskState::Done: return "[✓]";
        case TaskState::Delayed: return "[-]";
        case TaskState::Open: return "[ ]";
    }
    return "[ ]";
}

static std::filesystem::path fsPath(const std::string& utf8Path) {
    return std::filesystem::u8path(utf8Path);
}

static bool readExact(std::istream& in, void* dst, size_t n) {
    if (n == 0) return true;
    in.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(n));
    return static_cast<size_t>(in.gcount()) == n;
}

class Store {
public:
    std::string path;
    std::vector<Task> tasks;
    int nextId = 1;

    bool load(const std::string& dbPath, std::string& err);
    bool save(std::string& err) const;
    bool persist(std::string& err);

    Task* find(int id);
    const Task* find(int id) const;
    int insert(const std::string& description);
    void eraseAt(size_t index);

    int countDone() const;
    int countOpen() const;

private:
    static constexpr size_t kMaxTasks = 10000000;
    static constexpr size_t kMaxBlob = 64u * 1024u * 1024u;
};

bool Store::load(const std::string& dbPath, std::string& err) {
    std::filesystem::path file = fsPath(dbPath);
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) {
        path = dbPath;
        tasks.clear();
        nextId = 1;
        return true;
    }
    if (std::filesystem::is_directory(file, ec)) {
        err = "cannot open database \"" + dbPath + "\": it is a directory";
        return false;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        err = "cannot open database \"" + dbPath + "\" for reading";
        return false;
    }
    in.seekg(0, std::ios::end);
    std::streamoff fileSize = in.tellg();
    in.seekg(0, std::ios::beg);
    if (fileSize < 0) {
        err = "cannot determine the size of \"" + dbPath + "\"";
        return false;
    }
    if (fileSize == 0) {
        path = dbPath;
        tasks.clear();
        nextId = 1;
        return true;
    }

    size_t count = 0;
    int storedNextId = 0;
    bool hasNotes = false;
    if (!readExact(in, &count, sizeof count) ||
        !readExact(in, &storedNextId, sizeof storedNextId) ||
        !readExact(in, &hasNotes, sizeof hasNotes)) {
        err = "database \"" + dbPath + "\" is truncated (bad header)";
        return false;
    }
    if (count > kMaxTasks) {
        err = "database \"" + dbPath + "\" is corrupt (implausible task count)";
        return false;
    }
    // Every record needs at least 37 bytes; a larger count means the header
    // is damaged, so refuse before allocating.
    const size_t kMinRecordBytes = 4 + 1 + 8 + 8 + 8 + 8;
    if (count > static_cast<size_t>(fileSize) / kMinRecordBytes + 1) {
        err = "database \"" + dbPath + "\" is corrupt (implausible task count)";
        return false;
    }

    std::vector<Task> loaded;
    loaded.reserve(count);
    int maxId = 0;
    for (size_t i = 0; i < count; ++i) {
        Task task;
        bool completed = false;
        size_t length = 0;
        if (!readExact(in, &task.id, sizeof task.id) ||
            !readExact(in, &completed, sizeof completed) ||
            !readExact(in, &task.createdTime, sizeof task.createdTime) ||
            !readExact(in, &task.completedTime, sizeof task.completedTime) ||
            !readExact(in, &length, sizeof length)) {
            err = "database \"" + dbPath + "\" is truncated (task " + std::to_string(i + 1) + ")";
            return false;
        }
        if (length > kMaxBlob) {
            err = "database \"" + dbPath + "\" is corrupt (description too long)";
            return false;
        }
        task.description.resize(length);
        if (length > 0 && !readExact(in, &task.description[0], length)) {
            err = "database \"" + dbPath + "\" is truncated (task " + std::to_string(i + 1) +
                  " description)";
            return false;
        }
        task.completed = completed;
        if (hasNotes) {
            size_t notesLength = 0;
            if (!readExact(in, &notesLength, sizeof notesLength)) {
                err = "database \"" + dbPath + "\" is truncated (task " + std::to_string(i + 1) +
                      " notes)";
                return false;
            }
            if (notesLength > kMaxBlob) {
                err = "database \"" + dbPath + "\" is corrupt (notes too long)";
                return false;
            }
            task.notes.resize(notesLength);
            if (notesLength > 0 && !readExact(in, &task.notes[0], notesLength)) {
                err = "database \"" + dbPath + "\" is truncated (task " + std::to_string(i + 1) +
                      " notes)";
                return false;
            }
        }
        maxId = std::max(maxId, task.id);
        loaded.push_back(std::move(task));
    }

    tasks = std::move(loaded);
    path = dbPath;
    nextId = storedNextId;
    if (nextId <= maxId) nextId = maxId + 1;
    if (nextId < 1) nextId = 1;
    return true;
}

bool Store::save(std::string& err) const {
    std::filesystem::path file = fsPath(path);
    std::filesystem::path temp = file;
    temp += ".tmp";

    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) {
            err = "cannot write database \"" + path + "\"";
            return false;
        }
        size_t count = tasks.size();
        int storedNextId = nextId;
        bool hasNotes = true;
        out.write(reinterpret_cast<const char*>(&count), sizeof count);
        out.write(reinterpret_cast<const char*>(&storedNextId), sizeof storedNextId);
        out.write(reinterpret_cast<const char*>(&hasNotes), sizeof hasNotes);
        for (const Task& task : tasks) {
            int id = task.id;
            bool completed = task.completed;
            time_t created = task.createdTime;
            time_t finished = task.completedTime;
            size_t length = task.description.size();
            out.write(reinterpret_cast<const char*>(&id), sizeof id);
            out.write(reinterpret_cast<const char*>(&completed), sizeof completed);
            out.write(reinterpret_cast<const char*>(&created), sizeof created);
            out.write(reinterpret_cast<const char*>(&finished), sizeof finished);
            out.write(reinterpret_cast<const char*>(&length), sizeof length);
            if (length > 0) out.write(task.description.data(), static_cast<std::streamsize>(length));
            size_t notesLength = task.notes.size();
            out.write(reinterpret_cast<const char*>(&notesLength), sizeof notesLength);
            if (notesLength > 0) out.write(task.notes.data(), static_cast<std::streamsize>(notesLength));
        }
        out.flush();
        if (!out) {
            out.close();
            std::error_code removeEc;
            std::filesystem::remove(temp, removeEc);
            err = "failed while writing database \"" + path + "\"";
            return false;
        }
    }

    std::error_code ec;
    std::filesystem::rename(temp, file, ec);
    if (!ec) return true;
#if defined(_WIN32)
    if (MoveFileExW(temp.wstring().c_str(), file.wstring().c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
#endif
    std::error_code removeEc;
    std::filesystem::remove(temp, removeEc);
    err = "cannot replace database \"" + path + "\": " + ec.message();
    return false;
}

bool Store::persist(std::string& err) {
    if (save(err)) return true;
    // Keep memory and disk in agreement after a failed write.
    std::string reloadErr;
    load(path, reloadErr);
    return false;
}

Task* Store::find(int id) {
    for (Task& task : tasks) {
        if (task.id == id) return &task;
    }
    return nullptr;
}

const Task* Store::find(int id) const {
    for (const Task& task : tasks) {
        if (task.id == id) return &task;
    }
    return nullptr;
}

int Store::insert(const std::string& description) {
    int id = nextId++;
    Task task;
    task.id = id;
    task.description = description;
    task.createdTime = std::time(nullptr);
    tasks.push_back(std::move(task));
    return id;
}

void Store::eraseAt(size_t index) {
    if (index < tasks.size()) tasks.erase(tasks.begin() + static_cast<std::ptrdiff_t>(index));
}

int Store::countDone() const {
    int done = 0;
    for (const Task& task : tasks) {
        if (task.completed) ++done;
    }
    return done;
}

int Store::countOpen() const {
    return static_cast<int>(tasks.size()) - countDone();
}

// ===========================================================================
// Table rendering: sqlite3 ".mode column" layout
// ===========================================================================

enum Filter { FILTER_ALL, FILTER_UNFINISHED };

static const char* filterName(Filter filter) {
    switch (filter) {
        case FILTER_ALL: return "all";
        case FILTER_UNFINISHED: return "open";
    }
    return "all";
}

struct Cell {
    std::string text;
    bool numeric = false;
};

static Cell textCell(std::string text) {
    Cell cell;
    cell.text = std::move(text);
    return cell;
}

static Cell numCell(long long value) {
    Cell cell;
    cell.text = std::to_string(value);
    cell.numeric = true;
    return cell;
}

static std::vector<std::string> headersFor(Filter filter) {
    switch (filter) {
        case FILTER_ALL:
            return {"Status", "ID", "Description", "Created Time", "Finished Time"};
        case FILTER_UNFINISHED:
            return {"Description", "Created Time"};
    }
    return headersFor(FILTER_ALL);
}

static std::vector<Cell> taskRow(const Task& task, Filter filter) {
    TaskState state = stateOf(task);
    std::vector<Cell> row;
    if (filter == FILTER_ALL) {
        row.push_back(textCell(statusText(state)));
        row.push_back(numCell(task.id));
    }
    row.push_back(textCell(task.description));
    row.push_back(textCell(formatTime(task.createdTime)));
    if (filter != FILTER_UNFINISHED) row.push_back(textCell(formatTime(task.completedTime)));
    return row;
}

// Builds header, dashed rule and rows.  Columns are sized to the widest
// value; when the table is wider than maxWidth the widest column shrinks and
// its cells are ellipsized.
static std::vector<std::string> buildTable(const std::vector<std::string>& headers,
                                           const std::vector<std::vector<Cell>>& rows,
                                           int maxWidth) {
    const size_t ncols = headers.size();
    if (ncols == 0) return {};
    std::vector<int> widths(ncols, 0);
    std::vector<std::vector<std::string>> texts(rows.size(),
                                                std::vector<std::string>(ncols));
    std::vector<bool> numeric(ncols, false);
    auto widthOf = [](const std::string& text) {
        return static_cast<int>(std::min<size_t>(utf8::displayWidth(text), 100000));
    };
    for (size_t j = 0; j < ncols; ++j) {
        widths[j] = widthOf(headers[j]);
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        for (size_t j = 0; j < ncols; ++j) {
            texts[i][j] = utf8::escapeForTable(rows[i][j].text);
            widths[j] = std::max(widths[j], widthOf(texts[i][j]));
            if (rows[i][j].numeric) numeric[j] = true;
        }
    }

    const int gap = 2;
    int total = gap * static_cast<int>(ncols - 1);
    for (int w : widths) total += w;

    // Keep the timestamps readable: shrink the description column first.
    size_t flexible = ncols;
    for (size_t j = 0; j < ncols; ++j) {
        if (headers[j] == "Description") {
            flexible = j;
            break;
        }
    }
    while (total > maxWidth && flexible < ncols && widths[flexible] > 12) {
        --widths[flexible];
        --total;
    }
    while (total > maxWidth) {
        size_t widest = 0;
        for (size_t j = 1; j < ncols; ++j) {
            if (widths[j] > widths[widest]) widest = j;
        }
        if (widths[widest] <= 6) break;
        --widths[widest];
        --total;
    }

    std::vector<std::string> lines;
    lines.reserve(rows.size() + 2);
    auto appendLine = [&](const std::vector<std::string>& cells, bool header) {
        std::string line;
        for (size_t j = 0; j < ncols; ++j) {
            if (j) line += "  ";
            std::string cell = cells[j];
            if (static_cast<int>(utf8::displayWidth(cell)) > widths[j]) {
                cell = utf8::truncateToWidth(cell, widths[j], "..");
            }
            line += header || !numeric[j] ? padToWidth(cell, widths[j])
                                          : padLeft(cell, widths[j]);
        }
        lines.push_back(std::move(line));
    };

    appendLine(headers, true);
    std::string rule;
    for (size_t j = 0; j < ncols; ++j) {
        if (j) rule += "  ";
        rule += std::string(static_cast<size_t>(widths[j]), '-');
    }
    lines.push_back(rule);
    for (const auto& textsRow : texts) appendLine(textsRow, false);
    return lines;
}

// ===========================================================================
// Keyboard events and key sources
// ===========================================================================

struct KeyEvent {
    enum Type {
        Character,
        Up,
        Down,
        Left,
        Right,
        Home,
        End,
        Delete,
        Backspace,
        Enter,
        Escape,
        CtrlC,
        Resize,
        Unknown
    } type = Unknown;
    std::string text;  // UTF-8 text for Character
};

class KeySource {
public:
    virtual ~KeySource() = default;
    virtual KeyEvent next() = 0;
};

// Scripted key sequence, used by the regression harness.
class ScriptedKeys : public KeySource {
public:
    void push(KeyEvent event) { events_.push_back(std::move(event)); }

    KeyEvent next() override {
        if (next_ >= events_.size()) {
            KeyEvent quit;
            quit.type = KeyEvent::CtrlC;
            return quit;
        }
        return events_[next_++];
    }

private:
    std::vector<KeyEvent> events_;
    size_t next_ = 0;
};

[[maybe_unused]] static std::string utf8FromCodePoint(unsigned cp) {
    std::string out;
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    return out;
}

#if defined(_WIN32)
class ConsoleKeys : public KeySource {
public:
    ConsoleKeys() {
        input_ = GetStdHandle(STD_INPUT_HANDLE);
        if (GetConsoleMode(input_, &savedMode_)) {
            DWORD mode = savedMode_;
            mode &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT |
                      ENABLE_MOUSE_INPUT | ENABLE_QUICK_EDIT_MODE);
            mode |= ENABLE_EXTENDED_FLAGS;
            if (SetConsoleMode(input_, mode)) {
                modeSaved_ = true;
            } else {
                DWORD fallback = savedMode_;
                fallback &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
                if (SetConsoleMode(input_, fallback)) modeSaved_ = true;
            }
        }
    }

    ~ConsoleKeys() override {
        if (modeSaved_) SetConsoleMode(input_, savedMode_);
    }

    KeyEvent next() override {
        for (;;) {
            INPUT_RECORD record;
            DWORD read = 0;
            if (!ReadConsoleInputW(input_, &record, 1, &read)) {
                KeyEvent quit;
                quit.type = KeyEvent::CtrlC;
                return quit;
            }
            if (record.EventType == WINDOW_BUFFER_SIZE_EVENT) {
                KeyEvent resize;
                resize.type = KeyEvent::Resize;
                return resize;
            }
            if (record.EventType != KEY_EVENT) continue;
            const KEY_EVENT_RECORD& key = record.Event.KeyEvent;
            if (!key.bKeyDown) continue;
            switch (key.wVirtualKeyCode) {
                case VK_UP: return named(KeyEvent::Up);
                case VK_DOWN: return named(KeyEvent::Down);
                case VK_LEFT: return named(KeyEvent::Left);
                case VK_RIGHT: return named(KeyEvent::Right);
                case VK_HOME: return named(KeyEvent::Home);
                case VK_END: return named(KeyEvent::End);
                case VK_DELETE: return named(KeyEvent::Delete);
                case VK_BACK: return named(KeyEvent::Backspace);
                case VK_RETURN: return named(KeyEvent::Enter);
                case VK_ESCAPE: return named(KeyEvent::Escape);
                default: break;
            }
            wchar_t unit = key.uChar.UnicodeChar;
            if (unit == 0x03) return named(KeyEvent::CtrlC);
            if (unit == 0) continue;
            if (unit < 0x20 || unit == 0x7F) continue;
            int repeat = std::max(1, static_cast<int>(key.wRepeatCount));
            for (int i = 0; i < std::min(repeat, 16); ++i) {
                appendUnit(unit);
            }
            if (!pending_.empty()) {
                KeyEvent event;
                event.type = KeyEvent::Character;
                event.text = std::move(pending_);
                pending_.clear();
                return event;
            }
        }
    }

private:
    static KeyEvent named(KeyEvent::Type type) {
        KeyEvent event;
        event.type = type;
        return event;
    }

    void appendUnit(wchar_t unit) {
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            highSurrogate_ = unit;
            haveHighSurrogate_ = true;
            return;
        }
        if (unit >= 0xDC00 && unit <= 0xDFFF) {
            if (!haveHighSurrogate_) return;
            unsigned cp = 0x10000 + ((static_cast<unsigned>(highSurrogate_) - 0xD800) << 10) +
                          (static_cast<unsigned>(unit) - 0xDC00);
            haveHighSurrogate_ = false;
            pending_ += utf8FromCodePoint(cp);
            return;
        }
        pending_ += utf8FromCodePoint(static_cast<unsigned>(unit));
    }

    HANDLE input_ = nullptr;
    DWORD savedMode_ = 0;
    bool modeSaved_ = false;
    std::string pending_;
    wchar_t highSurrogate_ = 0;
    bool haveHighSurrogate_ = false;
};
#endif

// Reads raw bytes and understands ANSI escape sequences.  It is the primary
// reader on POSIX terminals and the fallback on Windows when stdin is a pipe
// instead of a console (for example MSYS2's mintty).
class AnsiKeys : public KeySource {
public:
    AnsiKeys() {
#if defined(_WIN32)
        fd_ = _fileno(stdin);
        if (fd_ >= 0) {
            savedMode_ = _setmode(fd_, _O_BINARY);
            binaryMode_ = savedMode_ != -1;
        }
#else
        if (tcgetattr(STDIN_FILENO, &saved_) == 0) {
            struct termios raw = saved_;
            raw.c_lflag &= ~(ICANON | ECHO | ISIG);
            raw.c_iflag &= ~(IXON | ICRNL);
            raw.c_cc[VMIN] = 1;
            raw.c_cc[VTIME] = 0;
            if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) modeSaved_ = true;
        }
#endif
    }

    ~AnsiKeys() override {
#if defined(_WIN32)
        if (binaryMode_) _setmode(fd_, savedMode_);
#else
        if (modeSaved_) tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
#endif
    }

    KeyEvent next() override {
        unsigned char first = 0;
        if (!readByte(first)) {
            KeyEvent quit;
            quit.type = KeyEvent::CtrlC;
            return quit;
        }
        if (first == 0x1B) return escapeSequence();
        if (first == 0x03) return named(KeyEvent::CtrlC);
        if (first == 0x0D || first == 0x0A) return named(KeyEvent::Enter);
        if (first == 0x7F || first == 0x08) return named(KeyEvent::Backspace);
        if (first < 0x20) return named(KeyEvent::Unknown);

        std::string bytes(1, static_cast<char>(first));
        int extra = 0;
        if ((first & 0xE0) == 0xC0) {
            extra = 1;
        } else if ((first & 0xF0) == 0xE0) {
            extra = 2;
        } else if ((first & 0xF8) == 0xF0) {
            extra = 3;
        }
        for (int k = 0; k < extra; ++k) {
            unsigned char continuation = 0;
            if (!readByte(continuation)) break;
            bytes += static_cast<char>(continuation);
        }
        KeyEvent event;
        event.type = KeyEvent::Character;
        event.text = std::move(bytes);
        return event;
    }

private:
    static KeyEvent named(KeyEvent::Type type) {
        KeyEvent event;
        event.type = type;
        return event;
    }

    bool readByte(unsigned char& byte) {
#if defined(_WIN32)
        if (fd_ < 0) return false;
        return _read(fd_, &byte, 1) == 1;
#else
        return ::read(STDIN_FILENO, &byte, 1) == 1;
#endif
    }

    bool waitInput(int milliseconds) {
#if defined(_WIN32)
        HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
        for (int waited = 0;; waited += 5) {
            DWORD available = 0;
            if (PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr) &&
                available > 0) {
                return true;
            }
            if (waited >= milliseconds) return false;
            Sleep(5);
        }
#else
        struct pollfd descriptor;
        descriptor.fd = STDIN_FILENO;
        descriptor.events = POLLIN;
        descriptor.revents = 0;
        return ::poll(&descriptor, 1, milliseconds) > 0;
#endif
    }

    KeyEvent escapeSequence() {
        if (!waitInput(20)) return named(KeyEvent::Escape);
        unsigned char second = 0;
        if (!readByte(second)) return named(KeyEvent::Escape);
        if (second != '[' && second != 'O') return named(KeyEvent::Unknown);
        std::string sequence;
        while (sequence.size() < 6 && waitInput(10)) {
            unsigned char byte = 0;
            if (!readByte(byte)) break;
            sequence += static_cast<char>(byte);
            if (std::isalpha(byte) || byte == '~') break;
        }
        if (sequence == "A") return named(KeyEvent::Up);
        if (sequence == "B") return named(KeyEvent::Down);
        if (sequence == "C") return named(KeyEvent::Right);
        if (sequence == "D") return named(KeyEvent::Left);
        if (sequence == "H") return named(KeyEvent::Home);
        if (sequence == "F") return named(KeyEvent::End);
        if (sequence == "1~" || sequence == "7~") return named(KeyEvent::Home);
        if (sequence == "4~" || sequence == "8~") return named(KeyEvent::End);
        if (sequence == "3~") return named(KeyEvent::Delete);
        return named(KeyEvent::Unknown);
    }

#if defined(_WIN32)
    int fd_ = -1;
    int savedMode_ = -1;
    bool binaryMode_ = false;
#else
    struct termios saved_{};
    bool modeSaved_ = false;
#endif
};

// ===========================================================================
// Terminal output
// ===========================================================================

class Terminal {
public:
    virtual ~Terminal() = default;
    virtual void write(const std::string& text) = 0;
    virtual void size(int& columns, int& rows) = 0;
};

class ConsoleTerminal : public Terminal {
public:
    void write(const std::string& text) override {
        std::cout << text;
        std::cout.flush();
    }

    void size(int& columns, int& rows) override {
#if defined(_WIN32)
        CONSOLE_SCREEN_BUFFER_INFO info;
        if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) {
            columns = info.srWindow.Right - info.srWindow.Left + 1;
            rows = info.srWindow.Bottom - info.srWindow.Top + 1;
            return;
        }
#else
        struct winsize window;
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &window) == 0 && window.ws_col > 0 &&
            window.ws_row > 0) {
            columns = window.ws_col;
            rows = window.ws_row;
            return;
        }
#endif
        columns = 80;
        rows = 24;
        if (const char* columnsEnv = std::getenv("COLUMNS")) {
            int value = std::atoi(columnsEnv);
            if (value > 0) columns = value;
        }
        if (const char* rowsEnv = std::getenv("LINES")) {
            int value = std::atoi(rowsEnv);
            if (value > 0) rows = value;
        }
    }
};

// String-backed terminal, used by the regression harness.
class StringTerminal : public Terminal {
public:
    void write(const std::string& text) override { output += text; }
    void size(int& columns, int& rows) override {
        columns = width;
        rows = height;
    }

    std::string output;
    int width = 100;
    int height = 30;
};

class ConsoleOutput {
public:
    bool init() {
#if defined(_WIN32)
        output_ = GetStdHandle(STD_OUTPUT_HANDLE);
        if (GetConsoleMode(output_, &savedMode_)) {
            if (!SetConsoleMode(output_, savedMode_ | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
                return false;
            }
            consoleMode_ = true;
        }
        // Without a console (mintty, pipes) the terminal handles ANSI itself.
#endif
        std::cout << "\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H";
        std::cout.flush();
        active_ = true;
        return true;
    }

    ~ConsoleOutput() {
        if (!active_) return;
        std::cout << "\x1b[?25h\x1b[?1049l";
        std::cout.flush();
#if defined(_WIN32)
        if (consoleMode_) SetConsoleMode(output_, savedMode_);
#endif
    }

private:
    bool active_ = false;
#if defined(_WIN32)
    HANDLE output_ = nullptr;
    DWORD savedMode_ = 0;
    bool consoleMode_ = false;
#endif
};

// ===========================================================================
// Notes editor layout (wrapped display lines)
// ===========================================================================

struct Segment {
    size_t begin = 0;
    size_t end = 0;
};

static std::vector<Segment> wrapSegments(const std::string& text, int width) {
    std::vector<Segment> segments;
    width = std::max(width, 1);
    size_t position = 0;
    for (;;) {
        size_t lineEnd = text.find('\n', position);
        size_t end = lineEnd == std::string::npos ? text.size() : lineEnd;
        if (position == end) segments.push_back(Segment{position, position});
        while (position < end) {
            size_t start = position;
            int used = 0;
            while (position < end) {
                int w = utf8::charWidth(text, position);
                if (used > 0 && used + w > width) break;
                used += w;
                position = utf8::nextBoundary(text, position);
            }
            segments.push_back(Segment{start, position});
        }
        if (lineEnd == std::string::npos) break;
        position = lineEnd + 1;
    }
    return segments;
}

struct CursorPosition {
    int row = 0;
    int column = 0;
};

static CursorPosition locateCursor(const std::vector<Segment>& segments, const std::string& text,
                                   size_t cursor, int width) {
    width = std::max(width, 1);
    for (size_t i = 0; i < segments.size(); ++i) {
        const Segment& segment = segments[i];
        if (cursor < segment.begin || cursor > segment.end) continue;
        if (cursor == segment.end && i + 1 < segments.size() &&
            segments[i + 1].begin == cursor) {
            return CursorPosition{static_cast<int>(i + 1), 0};
        }
        int column = static_cast<int>(
            utf8::displayWidth(text.substr(segment.begin, cursor - segment.begin)));
        if (column >= width) return CursorPosition{static_cast<int>(i + 1), 0};
        return CursorPosition{static_cast<int>(i), column};
    }
    return CursorPosition{static_cast<int>(segments.size()), 0};
}

// Byte offset of the cell at display column `column` inside `segment`.
static size_t offsetAtColumn(const std::string& text, const Segment& segment, int column) {
    size_t position = segment.begin;
    int used = 0;
    while (position < segment.end) {
        int w = utf8::charWidth(text, position);
        if (used + w > column) break;
        used += w;
        position = utf8::nextBoundary(text, position);
    }
    return position;
}

// ===========================================================================
// Application: table + input line + notes detail, driven by keys
// ===========================================================================

enum class Mode { List, Input, Detail };

enum class SortKey { None, Created, Finished };

class App {
public:
    App(Store store, Terminal& terminal, KeySource& keys, Filter initialFilter)
        : store_(std::move(store)),
          terminal_(terminal),
          keys_(keys),
          filter_(initialFilter) {
        rebuild();
    }

    int run() {
        render();
        while (running_) {
            KeyEvent event = keys_.next();
            if (event.type == KeyEvent::Resize) {
                render();
                continue;
            }
            handle(event);
            if (running_) render();
        }
        return 0;
    }

private:
    Store store_;
    Terminal& terminal_;
    KeySource& keys_;
    Filter filter_;
    Mode mode_ = Mode::List;
    std::vector<size_t> visible_;
    int selected_ = 0;
    int scroll_ = 0;
    std::string status_;
    std::string input_;
    size_t inputCursor_ = 0;
    int detailId_ = -1;
    std::string notes_;
    size_t notesCursor_ = 0;
    int notesScroll_ = 0;
    SortKey sortKey_ = SortKey::None;
    int sortDirection_ = 1;
    bool running_ = true;

    // -- state helpers -----------------------------------------------------

    void rebuild() {
        visible_.clear();
        for (size_t i = 0; i < store_.tasks.size(); ++i) {
            const Task& task = store_.tasks[i];
            TaskState state = stateOf(task);
            if (filter_ == FILTER_UNFINISHED && state != TaskState::Open) continue;
            visible_.push_back(i);
        }
        if (sortKey_ != SortKey::None && filter_ == FILTER_ALL && visible_.size() > 1) {
            std::stable_sort(visible_.begin(), visible_.end(), [this](size_t left, size_t right) {
                const Task& a = store_.tasks[left];
                const Task& b = store_.tasks[right];
                long long aKey = sortKey_ == SortKey::Created
                                     ? static_cast<long long>(a.createdTime)
                                     : static_cast<long long>(a.completedTime);
                long long bKey = sortKey_ == SortKey::Created
                                     ? static_cast<long long>(b.createdTime)
                                     : static_cast<long long>(b.completedTime);
                if (aKey == bKey) return false;
                return sortDirection_ > 0 ? aKey < bKey : aKey > bKey;
            });
        }
        if (visible_.empty()) {
            selected_ = -1;
        } else if (selected_ >= 0) {
            selected_ = std::min(selected_, static_cast<int>(visible_.size()) - 1);
        }
    }

    Task* selectedTask() {
        if (visible_.empty()) return nullptr;
        if (selected_ < 0 || selected_ >= static_cast<int>(visible_.size())) return nullptr;
        return &store_.tasks[visible_[static_cast<size_t>(selected_)]];
    }

    void selectTaskId(int id) {
        for (size_t i = 0; i < visible_.size(); ++i) {
            if (store_.tasks[visible_[i]].id == id) {
                selected_ = static_cast<int>(i);
                return;
            }
        }
        if (visible_.empty()) {
            selected_ = -1;
        } else {
            selected_ = std::min(std::max(selected_, 0), static_cast<int>(visible_.size()) - 1);
        }
    }

    void setFilter(Filter filter) {
        filter_ = filter;
        selected_ = 0;
        scroll_ = 0;
        rebuild();
        status_.clear();
    }

    void focusTable() {
        mode_ = Mode::List;
        if (visible_.empty()) {
            selected_ = -1;
            return;
        }
        selected_ = 0;
        scroll_ = 0;
    }

    // Sorting is available in the all view: left sorts by creation time,
    // right by finish time; pressing the same key again reverses the order.
    void setSort(SortKey key) {
        int selectedId = 0;
        if (Task* current = selectedTask()) selectedId = current->id;
        if (sortKey_ == key) {
            sortDirection_ = -sortDirection_;
        } else {
            sortKey_ = key;
            sortDirection_ = 1;
        }
        rebuild();
        if (selectedId != 0) selectTaskId(selectedId);
        setStatus(std::string("Sorted by ") +
                  (key == SortKey::Created ? "created" : "finished") +
                  (sortDirection_ > 0 ? " time (ascending)." : " time (descending)."));
    }

    bool persist() {
        std::string err;
        if (store_.persist(err)) return true;
        status_ = "Error: " + err;
        rebuild();
        return false;
    }

    void setStatus(const std::string& message) { status_ = message; }

    // -- key handling ------------------------------------------------------

    void handle(const KeyEvent& event) {
        if (event.type == KeyEvent::CtrlC) {
            if (mode_ == Mode::Detail) saveNotes();
            running_ = false;
            return;
        }
        switch (mode_) {
            case Mode::List: handleList(event); break;
            case Mode::Input: handleInput(event); break;
            case Mode::Detail: handleDetail(event); break;
        }
    }

    void handleList(const KeyEvent& event) {
        if (event.type == KeyEvent::Up) {
            if (visible_.empty()) return;
            if (selected_ < 0) selected_ = 0;
            else if (selected_ > 0) --selected_;
            return;
        }
        if (event.type == KeyEvent::Down) {
            if (visible_.empty()) return;
            if (selected_ < 0) selected_ = 0;
            else if (selected_ + 1 < static_cast<int>(visible_.size())) ++selected_;
            return;
        }
        if (event.type == KeyEvent::Left || event.type == KeyEvent::Right) {
            if (filter_ == FILTER_ALL) {
                setSort(event.type == KeyEvent::Left ? SortKey::Created : SortKey::Finished);
            }
            return;
        }
        if (event.type == KeyEvent::Delete) {
            deleteSelected();
            return;
        }
        if (event.type == KeyEvent::Enter) {
            openDetail();
            return;
        }
        if (event.type != KeyEvent::Character) return;
        if (event.text.size() != 1) return;
        char key = event.text[0];
        if (key >= 'A' && key <= 'Z') key = static_cast<char>(key - 'A' + 'a');
        switch (key) {
            // d/t act on the open list; b reverts a task in the all list.
            case 'd':
                if (filter_ == FILTER_UNFINISHED) completeSelected();
                break;
            case 't':
                if (filter_ == FILTER_UNFINISHED) delaySelected();
                break;
            case 'b':
            case 'c':
                if (filter_ == FILTER_ALL) reopenSelected();
                break;
            case 'f': setFilter(FILTER_ALL); break;
            case 'l': setFilter(FILTER_UNFINISHED); break;
            case 'i':
                mode_ = Mode::Input;
                if (inputCursor_ > input_.size()) inputCursor_ = input_.size();
                setStatus("Focus on input bar");
                break;
            case 'q': running_ = false; break;
            default: break;
        }
    }

    void handleInput(const KeyEvent& event) {
        switch (event.type) {
            case KeyEvent::Enter:
                addFromInput();
                break;
            case KeyEvent::Up:
            case KeyEvent::Down:
                // The GUI input bar forwards arrow keys to the table.
                focusTable();
                break;
            case KeyEvent::Escape:
                input_.clear();
                inputCursor_ = 0;
                setStatus("Add cancelled.");
                focusTable();
                break;
            case KeyEvent::Backspace:
                if (inputCursor_ > 0) {
                    size_t previous = utf8::previousBoundary(input_, inputCursor_);
                    input_.erase(previous, inputCursor_ - previous);
                    inputCursor_ = previous;
                }
                break;
            case KeyEvent::Delete:
                if (inputCursor_ < input_.size()) {
                    size_t next = utf8::nextBoundary(input_, inputCursor_);
                    input_.erase(inputCursor_, next - inputCursor_);
                }
                break;
            case KeyEvent::Left:
                if (inputCursor_ > 0) inputCursor_ = utf8::previousBoundary(input_, inputCursor_);
                break;
            case KeyEvent::Right:
                inputCursor_ = utf8::nextBoundary(input_, inputCursor_);
                break;
            case KeyEvent::Home:
                inputCursor_ = 0;
                break;
            case KeyEvent::End:
                inputCursor_ = input_.size();
                break;
            case KeyEvent::Character:
                input_.insert(inputCursor_, event.text);
                inputCursor_ += event.text.size();
                break;
            default:
                break;
        }
    }

    void handleDetail(const KeyEvent& event) {
        if (event.type == KeyEvent::Escape) {
            saveNotes();
            return;
        }
        switch (event.type) {
            case KeyEvent::Enter:
                insertNotes("\n");
                break;
            case KeyEvent::Backspace:
                if (notesCursor_ > 0) {
                    size_t previous = utf8::previousBoundary(notes_, notesCursor_);
                    notes_.erase(previous, notesCursor_ - previous);
                    notesCursor_ = previous;
                }
                break;
            case KeyEvent::Delete:
                if (notesCursor_ < notes_.size()) {
                    size_t next = utf8::nextBoundary(notes_, notesCursor_);
                    notes_.erase(notesCursor_, next - notesCursor_);
                }
                break;
            case KeyEvent::Left:
                notesCursor_ = utf8::previousBoundary(notes_, notesCursor_);
                break;
            case KeyEvent::Right:
                notesCursor_ = utf8::nextBoundary(notes_, notesCursor_);
                break;
            case KeyEvent::Home:
                notesCursor_ = lineStart(notesCursor_);
                break;
            case KeyEvent::End:
                notesCursor_ = lineEnd(notesCursor_);
                break;
            case KeyEvent::Up:
                moveNotesVertically(-1);
                break;
            case KeyEvent::Down:
                moveNotesVertically(1);
                break;
            case KeyEvent::Character:
                insertNotes(event.text);
                break;
            default:
                break;
        }
    }

    void completeSelected() {
        Task* task = selectedTask();
        if (task == nullptr) {
            setStatus("Error: Please select a task to complete");
            return;
        }
        if (stateOf(*task) != TaskState::Open) {
            setStatus("Task is already completed!");
            return;
        }
        int id = task->id;
        task->completed = true;
        task->completedTime = std::time(nullptr);
        if (!persist()) return;
        rebuild();
        selectTaskId(id);
        setStatus("Task marked as completed!");
    }

    // b (all view): move a completed or delayed task back to the open list.
    void reopenSelected() {
        Task* task = selectedTask();
        if (task == nullptr) {
            setStatus("Error: Please select a task to reopen");
            return;
        }
        if (stateOf(*task) == TaskState::Open) {
            setStatus("Task is already uncompleted!");
            return;
        }
        int id = task->id;
        task->completed = false;
        task->completedTime = 0;
        if (!persist()) return;
        rebuild();
        selectTaskId(id);
        setStatus("Task marked as uncompleted!");
    }

    // t (open view): park a task so it leaves the open list and shows as [-]
    // in the all view.
    void delaySelected() {
        Task* task = selectedTask();
        if (task == nullptr) {
            setStatus("Error: Please select a task to delay");
            return;
        }
        if (stateOf(*task) != TaskState::Open) return;
        int id = task->id;
        task->completed = true;
        task->completedTime = 0;
        if (!persist()) return;
        rebuild();
        selectTaskId(id);
        setStatus("Task marked as delayed!");
    }

    void deleteSelected() {
        Task* task = selectedTask();
        if (task == nullptr) {
            setStatus("Error: Please select a task to delete");
            return;
        }
        size_t index = visible_[static_cast<size_t>(selected_)];
        store_.eraseAt(index);
        if (!persist()) return;
        rebuild();
        setStatus("Task deleted!");
    }

    void openDetail() {
        Task* task = selectedTask();
        if (task == nullptr) {
            setStatus("Error: Please select a task");
            return;
        }
        detailId_ = task->id;
        notes_ = task->notes;
        notesCursor_ = notes_.size();
        notesScroll_ = 0;
        mode_ = Mode::Detail;
        status_.clear();
    }

    void saveNotes() {
        Task* task = store_.find(detailId_);
        if (task != nullptr) {
            task->notes = notes_;
            if (!persist()) return;
        }
        mode_ = Mode::List;
        setStatus("Notes saved.");
        rebuild();
        selectTaskId(detailId_);
    }

    void addFromInput() {
        if (input_.empty()) {
            setStatus("Error: Task description cannot be empty");
            return;
        }
        int id = store_.insert(input_);
        if (!persist()) return;
        rebuild();
        selectTaskId(id);
        mode_ = Mode::List;
        input_.clear();
        inputCursor_ = 0;
        setStatus("Task added successfully!");
    }

    // -- notes editing helpers --------------------------------------------

    void insertNotes(const std::string& text) {
        notes_.insert(notesCursor_, text);
        notesCursor_ += text.size();
    }

    size_t lineStart(size_t cursor) const {
        if (cursor == 0) return 0;
        size_t newline = notes_.rfind('\n', cursor - 1);
        if (newline == std::string::npos) return 0;
        return newline + 1;
    }

    size_t lineEnd(size_t cursor) const {
        size_t newline = notes_.find('\n', cursor);
        return newline == std::string::npos ? notes_.size() : newline;
    }

    int contentWidth() {
        int columns = 80;
        int rows = 24;
        terminal_.size(columns, rows);
        return std::max(1, columns - 1);
    }

    void moveNotesVertically(int delta) {
        int width = contentWidth();
        auto segments = wrapSegments(notes_, width);
        CursorPosition position = locateCursor(segments, notes_, notesCursor_, width);
        int target = position.row + delta;
        if (target < 0) return;
        if (target >= static_cast<int>(segments.size())) {
            notesCursor_ = notes_.size();
            return;
        }
        notesCursor_ = offsetAtColumn(notes_, segments[static_cast<size_t>(target)],
                                      position.column);
    }

    // -- rendering ---------------------------------------------------------

    void render() {
        int columns = 80;
        int rows = 24;
        terminal_.size(columns, rows);
        columns = std::max(columns, 1);
        rows = std::max(rows, 1);
        if (columns < 40 || rows < 10) {
            terminal_.write("\x1b[H\x1b[2J\x1b[?25lTerminal too small");
            return;
        }
        const int width = columns - 1;
        std::vector<std::string> lines;
        int inverseLine = -1;
        int cursorRow = -1;
        int cursorColumn = 0;

        if (mode_ == Mode::Detail) {
            renderDetail(lines, inverseLine, cursorRow, cursorColumn, width, rows);
        } else {
            renderList(lines, inverseLine, cursorRow, cursorColumn, width, rows);
        }

        while (static_cast<int>(lines.size()) < rows) lines.push_back(std::string());
        if (static_cast<int>(lines.size()) > rows) lines.resize(static_cast<size_t>(rows));

        std::string frame = "\x1b[H\x1b[?25l";
        for (int i = 0; i < rows; ++i) {
            std::string line;
            if (i == inverseLine) {
                line = padToWidth(lines[static_cast<size_t>(i)], width);
                line = "\x1b[7m" + line + "\x1b[0m";
            } else {
                line = fitToWidth(lines[static_cast<size_t>(i)], width);
            }
            frame += line;
            frame += i + 1 < rows ? "\x1b[K\n" : "\x1b[K";
        }
        frame += "\x1b[J";
        if (cursorRow >= 0) {
            int r = std::min(std::max(cursorRow, 0), rows - 1) + 1;
            int c = std::min(std::max(cursorColumn, 0), width - 1) + 1;
            frame += "\x1b[" + std::to_string(r) + ";" + std::to_string(c) + "H\x1b[?25h";
        }
        terminal_.write(frame);
    }

    void renderList(std::vector<std::string>& lines, int& inverseLine, int& cursorRow,
                    int& cursorColumn, int width, int rows) {
        std::vector<std::vector<Cell>> data;
        data.reserve(visible_.size());
        for (size_t index : visible_) data.push_back(taskRow(store_.tasks[index], filter_));
        std::vector<std::string> table = buildTable(headersFor(filter_), data,
                                                    std::max(10, width - 2));

        std::string title = "Task Manager   " + store_.path;
        std::string counts = std::string("filter: ") + filterName(filter_) + " (" +
                             std::to_string(visible_.size());
        if (filter_ != FILTER_ALL) counts += " of " + std::to_string(store_.tasks.size());
        counts += ")";
        int delayedCount = 0;
        for (const Task& task : store_.tasks) {
            if (stateOf(task) == TaskState::Delayed) ++delayedCount;
        }
        if (delayedCount > 0) counts += "  delay: " + std::to_string(delayedCount);
        if (sortKey_ != SortKey::None && filter_ == FILTER_ALL) {
            counts += "  sort: ";
            counts += sortKey_ == SortKey::Created ? "created" : "finished";
            counts += sortDirection_ > 0 ? " asc" : " desc";
        }
        lines.push_back(composeTitle(title, counts, width));
        lines.push_back(std::string());
        lines.push_back("  " + table[0]);
        lines.push_back("  " + table[1]);

        const bool inputMode = mode_ == Mode::Input;
        int capacity = std::max(1, rows - 7 - (inputMode ? 1 : 0));
        int maxScroll = std::max(0, static_cast<int>(visible_.size()) - capacity);
        scroll_ = std::min(std::max(scroll_, 0), maxScroll);
        if (selected_ >= 0) {
            if (selected_ < scroll_) scroll_ = selected_;
            if (selected_ >= scroll_ + capacity) scroll_ = selected_ - capacity + 1;
        }
        scroll_ = std::min(std::max(scroll_, 0), maxScroll);

        for (int i = 0; i < capacity; ++i) {
            int visibleIndex = scroll_ + i;
            if (visibleIndex >= static_cast<int>(visible_.size())) {
                lines.push_back(std::string());
                continue;
            }
            bool isSelected = selected_ >= 0 && visibleIndex == selected_;
            std::string gutter = isSelected ? "> " : "  ";
            lines.push_back(gutter + table[2 + static_cast<size_t>(visibleIndex)]);
            if (isSelected) inverseLine = static_cast<int>(lines.size()) - 1;
        }
        lines.push_back(std::string());
        if (inputMode) {
            lines.push_back("New task: " + input_);
            cursorRow = static_cast<int>(lines.size()) - 1;
            cursorColumn = 10 + static_cast<int>(utf8::displayWidth(input_.substr(0, inputCursor_)));
        }
        lines.push_back(status_);
        if (inputMode) {
            lines.push_back("Enter: add   Esc: cancel   Backspace: delete");
        } else if (filter_ == FILTER_ALL) {
            lines.push_back("f:all  l:open  i:new  enter:detail  del  b:reopen  ←/→:sort  q:quit");
        } else {
            lines.push_back("f:all  l:open  i:new  enter:detail  del  d:done  t:delay  q:quit");
        }
    }

    void renderDetail(std::vector<std::string>& lines, int& inverseLine, int& cursorRow,
                      int& cursorColumn, int width, int rows) {
        (void)inverseLine;
        const Task* task = store_.find(detailId_);
        std::string title = task != nullptr ? task->description : "(task unavailable)";
        std::string meta = task != nullptr ? taskMeta(*task) : std::string();
        lines.push_back(fitToWidth(title, width));
        lines.push_back(fitToWidth(meta, width));
        lines.push_back(std::string(static_cast<size_t>(width), '-'));

        int capacity = std::max(1, rows - 5);
        std::vector<Segment> segments = wrapSegments(notes_, width);
        CursorPosition cursor = locateCursor(segments, notes_, notesCursor_, width);
        if (cursor.row < notesScroll_) notesScroll_ = cursor.row;
        if (cursor.row >= notesScroll_ + capacity) notesScroll_ = cursor.row - capacity + 1;
        notesScroll_ = std::max(notesScroll_, 0);

        for (int i = 0; i < capacity; ++i) {
            int index = notesScroll_ + i;
            if (index >= 0 && index < static_cast<int>(segments.size())) {
                const Segment& segment = segments[static_cast<size_t>(index)];
                lines.push_back(notes_.substr(segment.begin, segment.end - segment.begin));
            } else {
                lines.push_back(std::string());
            }
        }
        lines.push_back(status_);
        lines.push_back("Esc: back (auto-saved)   Enter: newline   arrows: move");
        cursorRow = 3 + (cursor.row - notesScroll_);
        cursorColumn = cursor.column;
    }

    static std::string taskMeta(const Task& task) {
        std::string meta = "id " + std::to_string(task.id) + "   " +
                           (task.completed ? "[x] done" : "[ ] open");
        std::string created = formatTime(task.createdTime);
        if (!created.empty()) meta += "   created " + created;
        std::string finished = formatTime(task.completedTime);
        if (!finished.empty()) meta += "   finished " + finished;
        return meta;
    }

    static std::string composeTitle(const std::string& left, const std::string& right,
                                    int width) {
        size_t leftWidth = utf8::displayWidth(left);
        size_t rightWidth = utf8::displayWidth(right);
        if (leftWidth + rightWidth + 2 <= static_cast<size_t>(width)) {
            return left + std::string(static_cast<size_t>(width) - leftWidth - rightWidth, ' ') +
                   right;
        }
        if (rightWidth + 2 <= static_cast<size_t>(width)) {
            int available = width - static_cast<int>(rightWidth) - 2;
            return padToWidth(fitToWidth(left, available), available) + "  " + right;
        }
        // The right side carries the filter/sort state, so keep that.
        return fitToWidth(right, width);
    }
};

// ===========================================================================
// Entry point
// ===========================================================================

static void printStaticTable(const Store& store, Filter filter) {
    std::vector<std::vector<Cell>> rows;
    for (const Task& task : store.tasks) {
        TaskState state = stateOf(task);
        if (filter == FILTER_UNFINISHED && state != TaskState::Open) continue;
        rows.push_back(taskRow(task, filter));
    }
    std::vector<std::string> lines = buildTable(headersFor(filter), rows, 100000);
    for (const std::string& line : lines) std::cout << line << '\n';
}

static void printUsage(std::ostream& out) {
    out << "Usage: taskcli [options] [DATABASE]\n"
           "\n"
           "A keyboard-driven task manager that shares tasks.dat with\n"
           "task_manager_gui.exe.  Tables are laid out like sqlite3's column mode.\n"
           "\n"
           "Options:\n"
           "  -f, --file FILE     database to open (default: tasks.dat)\n"
           "      --filter MODE   all | open (default)\n"
           "  -h, --help          show this help\n"
           "  -v, --version       show the version\n"
           "\n"
           "Keys:\n"
           "  f        all tasks (completed, open and delayed)\n"
           "  l        open tasks only\n"
           "  up/down  move the selection\n"
           "  i        create a task: type the text, Enter adds, Esc cancels\n"
           "  enter    edit the task notes (Esc saves and returns)\n"
           "  delete   delete the selected task\n"
           "  b        in the all view: move a task back to open\n"
           "  d        in the open view: mark the task completed\n"
           "  t        in the open view: delay the task ([-] in the all view)\n"
           "  left/right  in the all view: sort by created/finished time\n"
           "              (press the same arrow again to reverse the order)\n"
           "  q        quit (Ctrl+C also quits)\n"
           "\n"
           "Without an interactive terminal, taskcli prints the table and exits.\n";
}

static bool parseFilterName(const std::string& text, Filter& filter) {
    std::string name = lowerAscii(trim(text));
    if (name == "all" || name == "a" || name == "f") {
        filter = FILTER_ALL;
    } else if (name == "open" || name == "unfinished" || name == "todo" || name == "l") {
        filter = FILTER_UNFINISHED;
    } else {
        return false;
    }
    return true;
}

int main(int argc, char** argv) {
#if defined(_WIN32)
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) args.push_back(commandLineToUtf8(argv[i]));
#else
    std::vector<std::string> args(argv, argv + argc);
#endif

    std::string database = "tasks.dat";
    Filter filter = FILTER_UNFINISHED;
    bool showHelp = false;
    bool showVersion = false;

    for (size_t i = 1; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "-h" || arg == "--help") {
            showHelp = true;
        } else if (arg == "-v" || arg == "--version") {
            showVersion = true;
        } else if (arg == "-f" || arg == "--file") {
            if (i + 1 >= args.size()) {
                std::cerr << "Error: " << arg << " needs an argument\n";
                return 1;
            }
            database = args[++i];
        } else if (arg == "--filter") {
            if (i + 1 >= args.size()) {
                std::cerr << "Error: --filter needs an argument\n";
                return 1;
            }
            if (!parseFilterName(args[++i], filter)) {
                std::cerr << "Error: unknown filter \"" << args[i] << "\" (use all, open or done)\n";
                return 1;
            }
        } else if (!arg.empty() && arg[0] == '-' && arg != "-") {
            std::cerr << "Error: unknown option \"" << arg << "\"\n";
            return 1;
        } else {
            database = arg;
        }
    }

    if (showVersion) {
        std::cout << "taskcli " << kVersion << '\n';
        return 0;
    }
    if (showHelp) {
        printUsage(std::cout);
        return 0;
    }

    Store store;
    std::string err;
    if (!store.load(database, err)) {
        std::cerr << "Error: " << err << '\n';
        return 1;
    }

    const bool interactive = TASKCLI_ISATTY(TASKCLI_FILENO(stdin)) &&
                             TASKCLI_ISATTY(TASKCLI_FILENO(stdout));
    if (!interactive) {
        printStaticTable(store, filter);
        return 0;
    }

    ConsoleOutput output;
    if (!output.init()) {
        std::cerr << "Error: this terminal does not support ANSI escape sequences\n";
        return 1;
    }
    ConsoleTerminal terminal;
    std::unique_ptr<KeySource> keys;
#if defined(_WIN32)
    DWORD inputMode = 0;
    if (GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &inputMode)) {
        keys = std::make_unique<ConsoleKeys>();
    } else {
        keys = std::make_unique<AnsiKeys>();
    }
#else
    keys = std::make_unique<AnsiKeys>();
#endif
    App app(std::move(store), terminal, *keys, filter);
    return app.run();
}
