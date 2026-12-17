// Merchants table. See include/f3a/merchants.h.

#include "f3a/merchants.h"
#include "f3a/game_access.h"
#include "f3a/strings.h"
#include "f3a/logger.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace f3a::merchants {
namespace {

std::mutex g_mutex;
bool g_loaded = false;
bool g_resolved = false;
std::vector<std::string> g_modules;
std::vector<Row> g_raw;        // file numbering
std::vector<Row> g_rows;       // game numbering

template <class T> bool Get(FILE* f, T* v) { return std::fread(v, sizeof(T), 1, f) == 1; }

std::string Lower(std::string s)
{
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

void ResolveLocked()
{
    if (g_resolved || !g_loaded) return;
    g_resolved = true;
    std::vector<std::string> plugins = game::LoadedPlugins();
    if (plugins.empty()) plugins.push_back("Fallout3.esm");
    std::vector<int> byte(g_modules.size(), -1);
    for (size_t m = 0; m < g_modules.size(); ++m)
        for (size_t i = 0; i < plugins.size(); ++i)
            if (Lower(plugins[i]) == Lower(g_modules[m])) { byte[m] = (int)i; break; }
    auto map = [&](uint32_t id) -> uint32_t {
        uint32_t m = id >> 24;
        if (!id || m >= byte.size() || byte[m] < 0) return 0;
        return ((uint32_t)byte[m] << 24) | (id & 0x00FFFFFFu);
    };
    g_rows.clear();
    for (const auto& r : g_raw) {
        Row o = r;
        o.ref = map(r.ref);
        o.base = map(r.base);
        o.space = map(r.space);
        if (o.ref && o.base && o.space) g_rows.push_back(o);
    }
    F3A_INFO("Merchants: %u of %u for the loaded plugins", (unsigned)g_rows.size(),
             (unsigned)g_raw.size());
}

} // namespace

bool Load(const std::wstring& path)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) {
        F3A_INFO("Merchants: no table - no merchants listed");
        return false;
    }
    char magic[4];
    uint32_t version = 0, nm = 0, n = 0;
    bool ok = std::fread(magic, 1, 4, f) == 4 && std::memcmp(magic, "F3AM", 4) == 0 &&
              Get(f, &version) && version == 1 && Get(f, &nm) && Get(f, &n) &&
              nm >= 1 && nm <= 64 && n <= 10000;
    std::vector<std::string> modules;
    std::vector<Row> rows;
    for (uint32_t i = 0; ok && i < nm; ++i) {
        char name[64];
        ok = std::fread(name, 1, 64, f) == 64;
        name[63] = 0;
        if (ok) modules.push_back(name);
    }
    for (uint32_t i = 0; ok && i < n; ++i) {
        Row r{};
        ok = Get(f, &r.ref) && Get(f, &r.base) && Get(f, &r.space) && Get(f, &r.x) &&
             Get(f, &r.y) && Get(f, &r.z) && Get(f, &r.services);
        if (ok) ok = std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.z);
        if (ok) rows.push_back(r);
    }
    std::fclose(f);
    if (!ok) {
        F3A_INFO("Merchants: the table is damaged - not used");
        return false;
    }
    std::lock_guard<std::mutex> lk(g_mutex);
    g_modules = std::move(modules);
    g_raw = std::move(rows);
    g_loaded = true;
    g_resolved = false;
    F3A_INFO("Merchants: table read, %u merchants", (unsigned)g_raw.size());
    return true;
}

void Resolve()
{
    std::lock_guard<std::mutex> lk(g_mutex);
    ResolveLocked();
}

std::vector<Row> Rows()
{
    std::lock_guard<std::mutex> lk(g_mutex);
    ResolveLocked();
    return g_rows;
}

std::string OfferText(uint32_t s)
{
    // Goods first, then the services. Lights and "potions" are left out: no
    // goods of those kinds in Fallout 3 (the flags are left over).
    struct Word { uint32_t bit; const char* pl; const char* en; };
    static const Word kWords[] = {
        { kWeapons,  "broń",      "weapons" },
        { kArmor,    "pancerze",  "armor" },
        { kAlcohol,  "alkohol",   "alcohol" },
        { kBooks,    "książki",   "books" },
        { kFood,     "jedzenie",  "food" },
        { kChems,    "chemię",    "chems" },
        { kStimpaks, "stimpaki",  "stimpaks" },
        { kMisc,     "różności",  "misc items" },
        { kRepair,   "naprawę",   "repair" },
        { kTraining, "trening",   "training" },
        { kRecharge, "ładowanie", "recharging" },
    };
    std::string out;
    for (const auto& w : kWords) {
        if (!(s & w.bit)) continue;
        if (!out.empty()) out += ", ";
        out += strings::T(w.pl, w.en);
    }
    return out;
}

} // namespace f3a::merchants
