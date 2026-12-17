#pragma once

// The characters who give quests, from game data worked out offline
// (tools/generate_quest_givers.py -> givers.dat): the speakers of the
// dialogue lines that put a quest's first objective on the journal, with the
// quest the line belongs to (its dialogue is spoken only while that one runs).
// The scanner's "quest givers" category lists the nearest whose quest the
// player has not got yet.
//
// Ids are numbered in the file like the door table's (0 = Fallout3.esm, then
// the DLCs) and get each plugin's load-order byte once the game has loaded its
// plugins; a DLC that is not loaded is left out.

#include <cstdint>
#include <string>
#include <vector>

namespace f3a::questgivers {

// Read the table. False when missing (the category stays empty then).
bool Load(const std::wstring& path);

// Match the table to the plugins the game has loaded (done by the first
// question anyway).
void Resolve();

struct Row {
    uint32_t ref = 0;          // the placed character (running game's numbering)
    uint32_t base = 0;         // its base NPC / creature
    uint32_t quest = 0;        // the quest they give
    uint32_t dialogue = 0;     // the quest the giving line belongs to
    uint32_t space = 0;        // where the data puts them (interior cell or worldspace)
    float    x = 0, y = 0, z = 0;
    uint32_t flags = 0;        // the reference's record flags (0x800 starts disabled)
};

// Every row of the loaded plugins. Plain reads: any thread.
std::vector<Row> Rows();

} // namespace f3a::questgivers
