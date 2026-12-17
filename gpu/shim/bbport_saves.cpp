// SPDX-License-Identifier: GPL-2.0-or-later
// The in-game menu's Saves and Checkpoints pages (bbport_saves.h).
//
// The games keep up to ten campaign saves each, <saves>/SAVEDATA0<game><digit> with <name>.sce_sys/param.bin beside
// it (runtime_savedata.c); Continue starts the newest by param.bin's time. So Load only makes a save the newest and
// restarts the game, and no page ever writes over or removes a save.
//
// Checkpoint jumps (runtime_checkpoint.c) run on a practice copy: before the first jump the save in play is copied to
// <saves>.backups/u<game>/practice/, and until the game restarts that save mounts from the copy, so the jump and
// everything played after it stay out of the player's save. Keep makes the copy a new save of its own.
//
// The checkpoint a save is at: its USR-DATA body is Blowfish-encrypted (little-endian words) after a 12-byte header,
// and the decrypted body holds the task id at 0x9a8 (found by Mevlock, uncharted_pc-dev bbport_saves.cpp; the key is
// his find too). The checkpoint list is his table (bbport_checkpoints.inc).
#include "bbport_saves.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <system_error>

#include <openssl/blowfish.h>
#include <sys/stat.h>

extern "C" {
int runtime_savedata_dir(char* out, size_t size);
int runtime_savedata_campaign(char out[32]);
void runtime_savedata_set_practice(const char* name);
int runtime_savedata_wait_idle(unsigned timeout_ms);
void runtime_checkpoint_request(uint32_t task);
int runtime_checkpoint_practice(void);
void runtime_checkpoint_set_practice(int on);
int runtime_checkpoint_result(void);
int runtime_checkpoint_available(void);
int runtime_checkpoint_game(void);
void runtime_restart(void);
int bbport_saves_start_practice(void);
}

namespace fs = std::filesystem;

namespace {

struct TaskRow {
    int game;
    uint32_t task;
    int number, chapter;
    const char* chapter_title;
    const char* name;
};
const TaskRow tasks[] = {
#include "bbport_checkpoints.inc"
};

constexpr unsigned char blowfish_key[20] = {0x28, 0x53, 0x48, 0x5b, 0x40, 0x32, 0x3e, 0x72, 0x36, 0x32,
                                            0x25, 0x35, 0x2b, 0x51, 0x4b, 0x70, 0x79, 0x7c, 0x67, 0x36};
constexpr uint64_t task_offset = 0xc + 0x9a8;  // the 12-byte header, then the task id in the decrypted body

std::recursive_mutex lock;
std::string practice_name;  // the save that mounts from the practice copy (empty: none)

fs::path SavesDir() {
    char dir[600];
    return runtime_savedata_dir(dir, sizeof(dir)) ? fs::u8path(dir) : fs::path{};
}
std::string Name(int game, int digit) {
    return "SAVEDATA0" + std::to_string(game) + char('0' + digit);
}
fs::path PracticeDir(const fs::path& saves, int game) {
    fs::path p = saves;
    p += ".backups";
    return p / ("u" + std::to_string(game)) / "practice";
}
fs::path Meta(const fs::path& save) {
    fs::path p = save;
    p += ".sce_sys";
    return p;
}

BbSaves::Checkpoint Lookup(int game, uint32_t task) {
    BbSaves::Checkpoint c;
    c.task = task;
    for (const TaskRow& t : tasks) {
        if (t.game == game && t.task == task) {
            c.known = true;
            c.number = t.number;
            c.chapter = t.chapter;
            c.chapter_title = t.chapter_title;
            c.name = t.name;
            break;
        }
    }
    return c;
}

BbSaves::Checkpoint ReadCheckpoint(int game, const fs::path& save) {
    std::ifstream file(save / "USR-DATA", std::ios::binary);
    unsigned char block[8];
    if (!file.seekg(task_offset) || !file.read(reinterpret_cast<char*>(block), sizeof(block))) {
        return {};
    }
    BF_KEY key;
    BF_set_key(&key, sizeof(blowfish_key), blowfish_key);
    // Blowfish takes big-endian words; the save holds little-endian ones.
    unsigned char in[8], out[8];
    for (int i = 0; i < 8; ++i) {
        in[i] = block[(i & ~3) + 3 - (i & 3)];
    }
    BF_ecb_encrypt(in, out, &key, BF_DECRYPT);
    return Lookup(game, uint32_t(out[0]) << 24 | uint32_t(out[1]) << 16 | uint32_t(out[2]) << 8 | out[3]);
}

// A file's last write time as local "YYYY-MM-DD HH:MM" (empty when it cannot be read).
std::string Date(const fs::path& path) {
#ifdef _WIN32
    struct _stat64 st;
    if (_wstat64(path.c_str(), &st)) {
        return {};
    }
#else
    struct stat st;
    if (stat(path.c_str(), &st)) {
        return {};
    }
#endif
    const std::time_t t = st.st_mtime;
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char text[32];
    std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M", &tm);
    return text;
}

// The save in play: the campaign save the game opened last, else the newest (Continue's), else -1.
int InPlay(int game, const fs::path& saves) {
    char name[32];
    if (runtime_savedata_campaign(name) && name[9] == char('0' + game)) {
        return name[10] - '0';
    }
    int best = -1;
    fs::file_time_type newest{};
    for (int d = 0; d < 10; ++d) {
        std::error_code ec;
        const auto t = fs::last_write_time(Meta(saves / Name(game, d)) / "param.bin", ec);
        if (!ec && (best < 0 || t > newest)) {
            best = d;
            newest = t;
        }
    }
    return best;
}

int FreeDigit(int game, const fs::path& saves) {
    for (int d = 0; d < 10; ++d) {
        std::error_code ec;
        if (!fs::exists(saves / Name(game, d), ec) && !fs::exists(Meta(saves / Name(game, d)), ec)) {
            return d;
        }
    }
    return -1;
}

// `from` and its .sce_sys copied to `to` (which must not exist): into .tmp folders first, renamed when whole.
bool CopySave(const fs::path& from, const fs::path& to, std::string& message) {
    std::error_code ec;
    for (const auto& [src, dst] : {std::pair{from, to}, std::pair{Meta(from), Meta(to)}}) {
        fs::path tmp = dst;
        tmp += ".tmp";
        fs::remove_all(tmp, ec);
        fs::copy(src, tmp, fs::copy_options::recursive, ec);
        if (!ec) {
            fs::rename(tmp, dst, ec);
        }
        if (ec) {
            message = "Copy failed: " + ec.message();
            fs::remove_all(tmp, ec);
            return false;
        }
    }
    return true;
}

// The game saves at that moment: waited for (up to 3 s), false when it still does.
bool WaitIdle(std::string& message) {
    if (runtime_savedata_wait_idle(3000) < 0) {
        message = "The game is saving; try again in a moment.";
        return false;
    }
    return true;
}

bool MakeNewest(const fs::path& save, std::string& message) {
    std::error_code ec;
    fs::last_write_time(Meta(save) / "param.bin", fs::file_time_type::clock::now(), ec);
    if (ec) {
        message = "Could not mark the save: " + ec.message();
        return false;
    }
    return true;
}

bool StartPractice(std::string& message) {
    std::scoped_lock guard{lock};
    const int game = BbSaves::Game();
    const fs::path saves = SavesDir();
    char name[32];
    if (!game || saves.empty() || !runtime_savedata_campaign(name)) {
        message = "Start or continue a game first.";
        return false;
    }
    if (runtime_checkpoint_practice() && practice_name == name) {
        return true;
    }
    if (!WaitIdle(message)) {
        return false;
    }
    const fs::path practice = PracticeDir(saves, game);
    std::error_code ec;
    fs::remove_all(practice, ec);  // the last practice, never kept (Keep makes a save of its own)
    fs::create_directories(practice, ec);
    if (!CopySave(saves / name, practice / name, message)) {
        return false;
    }
    practice_name = name;
    runtime_savedata_set_practice(name);
    runtime_checkpoint_set_practice(1);
    const BbSaves::Checkpoint at = ReadCheckpoint(game, saves / name);
    std::printf("Saves: practice mode on: %s (chapter %d, checkpoint %d %s; task %08x) plays on a copy until the game "
                "restarts\n",
                name, at.chapter, at.number, at.name, at.task);
    return true;
}

} // namespace

extern "C" int bbport_saves_start_practice(void) {
    std::string message;
    if (!StartPractice(message)) {
        std::printf("Saves: practice mode not started: %s\n", message.c_str());
        return 0;
    }
    return 1;
}

namespace BbSaves {

int Game() {
    if (const int game = runtime_checkpoint_game()) {
        return game;
    }
    char name[32];
    return runtime_savedata_campaign(name) ? name[9] - '0' : 0;
}

std::vector<GameSave> Games(std::string& problem) {
    std::scoped_lock guard{lock};
    std::vector<GameSave> games;
    const int game = Game();
    const fs::path saves = SavesDir();
    if (!game || saves.empty()) {
        problem = "The saves are shown once the game has opened them.";
        return games;
    }
    const int in_play = InPlay(game, saves);
    int newest = -1;
    fs::file_time_type newest_time{};
    for (int d = 0; d < 10; ++d) {
        const fs::path save = saves / Name(game, d);
        std::error_code ec;
        if (!fs::is_directory(save, ec)) {
            continue;
        }
        GameSave g;
        g.digit = d;
        g.in_play = d == in_play;
        g.checkpoint = ReadCheckpoint(game, save);
        g.date = Date(Meta(save) / "param.bin");
        const auto t = fs::last_write_time(Meta(save) / "param.bin", ec);
        if (!ec && (newest < 0 || t > newest_time)) {
            newest = d;
            newest_time = t;
        }
        games.push_back(std::move(g));
    }
    for (GameSave& g : games) {
        g.newest = g.digit == newest;
    }
    problem.clear();
    return games;
}

bool Load(int digit, std::string& message) {
    std::scoped_lock guard{lock};
    const int game = Game();
    const fs::path saves = SavesDir();
    if (!game || saves.empty() || !WaitIdle(message) || !MakeNewest(saves / Name(game, digit), message)) {
        if (message.empty()) {
            message = "The saves are not open yet.";
        }
        return false;
    }
    std::printf("Saves: %s made the newest; restarting into it\n", Name(game, digit).c_str());
    runtime_restart();
    return true;
}

bool Copy(std::string& message) {
    std::scoped_lock guard{lock};
    const int game = Game();
    const fs::path saves = SavesDir();
    const int from = game && !saves.empty() ? InPlay(game, saves) : -1;
    if (from < 0) {
        message = "There is no save to copy yet.";
        return false;
    }
    const int to = FreeDigit(game, saves);
    if (to < 0) {
        message = "All ten save places are used. Delete one in the game's own Load menu first.";
        return false;
    }
    if (!WaitIdle(message) || !CopySave(saves / Name(game, from), saves / Name(game, to), message)) {
        return false;
    }
    // A second older than the original, so the save in play stays the one Continue starts.
    std::error_code ec;
    const auto t = fs::last_write_time(Meta(saves / Name(game, from)) / "param.bin", ec);
    if (!ec) {
        fs::last_write_time(Meta(saves / Name(game, to)) / "param.bin", t - std::chrono::seconds(1), ec);
    }
    message = "Copied Game " + std::to_string(from + 1) + " to Game " + std::to_string(to + 1) + ".";
    std::printf("Saves: %s copied to %s\n", Name(game, from).c_str(), Name(game, to).c_str());
    return true;
}

std::vector<Checkpoint> Checkpoints() {
    std::vector<Checkpoint> list;
    const int game = Game();
    for (const TaskRow& t : tasks) {
        if (t.game == game && t.number > 0) {
            list.push_back(Lookup(game, t.task));
        }
    }
    return list;
}

Checkpoint Current() {
    std::scoped_lock guard{lock};
    const int game = Game();
    const fs::path saves = SavesDir();
    char name[32];
    if (!game || saves.empty() || !runtime_savedata_campaign(name)) {
        return {};
    }
    if (runtime_checkpoint_practice() && practice_name == name) {
        return ReadCheckpoint(game, PracticeDir(saves, game) / name);
    }
    return ReadCheckpoint(game, saves / name);
}

bool JumpsAvailable() {
    return runtime_checkpoint_available() != 0;
}

bool Practising() {
    return runtime_checkpoint_practice() != 0;
}

bool Jump(const Checkpoint& target, std::string& message) {
    if (!JumpsAvailable()) {
        message = "Checkpoint jumps are not supported in this game version.";
        return false;
    }
    if (!StartPractice(message)) {
        return false;
    }
    std::printf("Saves: jump to checkpoint %d (%s, chapter %d)\n", target.number, target.name, target.chapter);
    runtime_checkpoint_request(target.task);
    return true;
}

bool KeepPractice(std::string& message) {
    std::scoped_lock guard{lock};
    const int game = Game();
    const fs::path saves = SavesDir();
    if (!Practising() || practice_name.empty() || saves.empty()) {
        message = "Practice mode is not on.";
        return false;
    }
    const int to = FreeDigit(game, saves);
    if (to < 0) {
        message = "All ten save places are used. Delete one in the game's own Load menu first.";
        return false;
    }
    const fs::path target = saves / Name(game, to);
    if (!WaitIdle(message) || !CopySave(PracticeDir(saves, game) / practice_name, target, message) ||
        !MakeNewest(target, message)) {
        return false;
    }
    std::printf("Saves: practice kept as %s; restarting into it\n", Name(game, to).c_str());
    runtime_checkpoint_set_practice(0);
    runtime_savedata_set_practice(nullptr);
    practice_name.clear();
    runtime_restart();
    return true;
}

int JumpResult() {
    return runtime_checkpoint_result();
}

} // namespace BbSaves
