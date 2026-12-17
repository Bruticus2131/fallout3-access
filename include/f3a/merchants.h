#pragma once

// The characters who trade, from game data worked out offline
// (tools/generate_merchants.py -> merchants.dat): every placed character with
// a merchant container, and what they deal in (their AI data's "Buys/Sells and
// Services" flags). The scanner's "merchants" category lists the nearest.
//
// Ids are numbered in the file like the door table's (0 = Fallout3.esm, then
// the DLCs) and get each plugin's load-order byte once the game has loaded its
// plugins; a DLC that is not loaded is left out.

#include <cstdint>
#include <string>
#include <vector>

namespace f3a::merchants {

// "Buys/Sells and Services" bits (NPC_/CREA AIDT +8).
enum : uint32_t {
    kWeapons  = 0x00001, kArmor    = 0x00002, kAlcohol  = 0x00004, kBooks   = 0x00008,
    kFood     = 0x00010, kChems    = 0x00020, kStimpaks = 0x00040, kMisc    = 0x00400,
    kTraining = 0x04000, kRecharge = 0x10000, kRepair   = 0x20000,
};

// Read the table. False when missing (the category stays empty then).
bool Load(const std::wstring& path);

// Match the table to the plugins the game has loaded (done by the first
// question anyway).
void Resolve();

struct Row {
    uint32_t ref = 0;        // the placed character (running game's numbering)
    uint32_t base = 0;       // its base NPC / creature
    uint32_t space = 0;      // where the data puts it (interior cell or worldspace)
    float    x = 0, y = 0, z = 0;
    uint32_t services = 0;   // the bits above
};

// Every merchant of the loaded plugins. Plain reads: any thread.
std::vector<Row> Rows();

// What a merchant offers, spoken: "broń, pancerze, jedzenie, naprawę"
// (in the mod's language). Empty when the flags name nothing.
std::string OfferText(uint32_t services);

} // namespace f3a::merchants
