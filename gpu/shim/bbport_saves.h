// SPDX-License-Identifier: GPL-2.0-or-later
// The in-game menu's Saves and Checkpoints pages (bbport_saves.cpp). Nothing here overwrites or deletes a save:
// Load makes a save the newest (the one the game's Continue starts) and restarts the game, Copy and Keep add a new
// save in the next free place, and checkpoint jumps play on a practice copy.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace BbSaves {

struct Checkpoint {
    bool known = false;
    uint32_t task = 0;
    int number = 0;  // the game's playable checkpoint number (0: a cutscene or set-up step)
    int chapter = 0;
    const char* chapter_title = "";
    const char* name = "";
};

// One of the game's campaign saves (SAVEDATA0<game><digit>: "Game <digit + 1>" in its lists).
struct GameSave {
    int digit = 0;
    bool in_play = false;  // the one the game plays on now
    bool newest = false;   // the one Continue starts
    Checkpoint checkpoint;
    std::string date;      // last saved, local time
};

// 1, 2 or 3 once the game runs (0 before).
int Game();
// The running game's saves, re-read from disk. Empty `problem` when they could be read.
std::vector<GameSave> Games(std::string& problem);
// Makes save `digit` the newest and restarts the game: Continue starts there.
bool Load(int digit, std::string& message);
// The save in play copied to the next free place (it stays the one in play).
bool Copy(std::string& message);
// The running game's checkpoints in game order (playable ones only).
std::vector<Checkpoint> Checkpoints();
// The checkpoint the save in play is at (its last autosave), `known` false when it cannot be read.
Checkpoint Current();
// The game's task jump is hooked (all three games, EU/US 1.00 and 1.02 code).
bool JumpsAvailable();
// Checkpoint jumps run on a practice copy until the game restarts.
bool Practising();
// Jumps to a checkpoint at the game's next frame; the first jump starts practice mode.
bool Jump(const Checkpoint& target, std::string& message);
// Practice copy kept as a new save, made the newest, and the game restarted there.
bool KeepPractice(std::string& message);
// The last jump once the game ran it: 1 done, -1 no such task, -2 not supported, 0 nothing new.
int JumpResult();

} // namespace BbSaves
