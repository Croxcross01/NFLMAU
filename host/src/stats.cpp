// Game stats: at the final whistle of every game (Play Now and Towers) each player's offence is read with the game's
// own database queries and added to mods/stats/games.txt, which the launcher's Stats page reads.
//
// The match database keeps PGOF (each player's offence this game; queried as 'FOGP', fields reversed: 'ayag' = gaya
// passing yards ...), PLGA (the players in the game) and GINF (the game). The players' ids come from the roster the
// game is using (its PLAY table: id, team, name, position); for the two teams' players the game is asked
//   select 'ayag' into ? and 'taag' into ? ... from 'FOGP' where 'DIGP' = ?
//
// games.txt, one game after another:
//   G <unix time> <mode: playnow|towers> <slot> <climb> <home id> <home score> <away id> <away score> <your team id or 0> <home name>|<away name>
//   P <team id> <pass yds> <att> <comp> <pass td> <int> <rush yds> <rush att> <rush td> <rec yds> <rec> <rec td> <pos> <first> <last>
#ifdef _WIN32
#include <windows.h>
#endif
#include "gamedb.h"
#include "host.h"
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <thread>

bool TowersCurrent(int& slot, long long& climb, int& team, int& opp, int& rung);   // towers.cpp
std::string TowersTeamName(int id);
uint32_t ModGuestQuery(const std::string& text, std::initializer_list<uint32_t> args);   // mod_hooks.cpp
uint32_t ModGuestQueryV(const std::string& text, const std::vector<uint32_t>& args);
uint32_t ModGuestAlloc(uint32_t n);
bool ReadOriginalEntry(const std::string& path, uint32_t entry, std::vector<uint8_t>& out);   // playbook_gen.cpp

extern int g_statsHookLinked;
namespace {
std::mutex g_m;
std::string g_gameDir, g_modsDir;
bool g_pending = false, g_done = false;
int g_home = 0, g_away = 0;
int g_final[2] = {}, g_wait = 0;
bool g_inMatch = false; int g_logLines = 0, g_qn = 0;
std::map<std::string, int> g_qseen;
std::string g_lastGinf;   // this match's teams (from the match setup, after Towers put its teams in)
uint32_t g_res[3] = {};
thread_local bool t_busy = false;   // our own queries pass through the query hook too

struct Pl { uint32_t id; int team, pos; std::string first, last; };
std::map<int, std::vector<Pl>> g_players;   // team id -> players (from the roster the game uses)

bool Exists(const std::string& p) { if (FILE* f = fopen(p.c_str(), "rb")) { fclose(f); return true; } return false; }
void LoadPlayers() {
    if (!g_players.empty()) return;
    std::string path;
    if (FILE* f = fopen((g_modsDir + "/roster.txt").c_str(), "rb")) {
        char b[256] = {}; if (fgets(b, sizeof b, f)) { std::string s = b; while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
            if (!s.empty() && Exists(g_modsDir + "/rosters/" + s + "/qkl_boot.ast")) path = g_modsDir + "/rosters/" + s + "/qkl_boot.ast"; }
        fclose(f);
    }
    if (path.empty() && Exists(g_modsDir + "/active/qkl_boot.ast")) path = g_modsDir + "/active/qkl_boot.ast";
    if (path.empty()) path = g_gameDir + "/qkl_boot.ast";
    std::vector<uint8_t> raw; gdb::Db db;
    if (!ReadOriginalEntry(path, 70, raw) || !db.Load(raw)) { fprintf(stderr, "[stats] could not read the players from %s\n", path.c_str()); return; }
    gdb::Table* P = db.T("PLAY"); if (!P) return;
    for (int i = 0; i < P->used; i++) {
        Pl p{db.Get(*P, i, "PGID"), (int)db.Get(*P, i, "TGID"), (int)db.Get(*P, i, "PPOS"), db.Str(*P, i, "PFNA"), db.Str(*P, i, "PLNA")};
        if (p.team >= 1 && p.team <= 40) g_players[p.team].push_back(p);
    }
    fprintf(stderr, "[stats] %zu teams of players from %s\n", g_players.size(), path.c_str());
}


// ---- our own stats, from the game's play-by-play lines (stats_hook.cpp) ----
struct Acc { int py = 0, att = 0, comp = 0, ptd = 0, ints = 0, ry = 0, ratt = 0, rtd = 0, cy = 0, rec = 0, ctd = 0, sacked = 0, sackYds = 0, drops = 0, defInt = 0, intYds = 0, fumRec = 0, kneel = 0; };
std::map<std::string, Acc> g_acc;          // name as the game writes it -> stats
std::map<uint32_t, int> g_playSeen;        // play number -> which writer counted it
int g_playsCounted = 0;

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '.' || s.back() == ' ')) s.pop_back();
    size_t i = 0; while (i < s.size() && s[i] == ' ') i++;
    return s.substr(i);
}
int Yards(const std::string& s) { return atoi(s.c_str()); }   // "23", "-4", "23 yards"
bool Cut(const std::string& s, const char* sep, std::string& a, std::string& b) {
    size_t p = s.find(sep); if (p == std::string::npos) return false;
    a = Trim(s.substr(0, p)); b = Trim(s.substr(p + strlen(sep))); return true;
}

// One play's line -> the players' stats. Both the long and the short forms.
void CountPlay(std::string t) {
    t = Trim(t);
    bool td = false;
    for (const char* pre : {"TD; ", "INT-TD; ", "INT-RET TD; ", "SAFETY; ", "INT-SAF; ", "SACK-SAF; ", "INT; ", "SACK; ", "FUM; ", "FUM-TD; ", "FUM-RET TD; ", "FUM-SAF; "})
        if (t.compare(0, strlen(pre), pre) == 0) { td = strstr(pre, "TD") != nullptr; std::string kind = pre; t = t.substr(strlen(pre));
            if (kind == "INT; " || kind == "INT-TD; " || kind == "INT-RET TD; " || kind == "INT-SAF; ") t = "#INT " + t;
            if (kind == "SACK; " || kind == "SACK-SAF; ") t = "#SACK " + t;
            if (kind.compare(0, 3, "FUM") == 0) t = "#FUM " + t;
            break; }
    if (t.find(" TD") != std::string::npos || t.find("for a TD") != std::string::npos || t.find("yard TD") != std::string::npos) td = true;
    std::string a, b, c, d;
    if (t.compare(0, 5, "#INT ") == 0) {   // short: "<qb> intercepted by <defender>"
        if (Cut(t.substr(5), " intercepted by ", a, b)) { g_acc[a].att++; g_acc[a].ints++; g_acc[b].defInt++; }
        return;
    }
    if (t.compare(0, 6, "#SACK ") == 0) {   // "<qb> for a 7yd loss" / "<qb> for 7yd loss"
        std::string r = t.substr(6); size_t p = r.find(" for ");
        if (p != std::string::npos) { a = Trim(r.substr(0, p)); std::string y = r.substr(p + 5); if (y.compare(0, 2, "a ") == 0) y = y.substr(2);
            g_acc[a].sacked++; g_acc[a].sackYds += abs(Yards(y)); }
        return;
    }
    if (t.compare(0, 5, "#FUM ") == 0) {   // "recovered by <team> <player> for ..."
        std::string r = t.substr(5); if (r.compare(0, 13, "recovered by ") == 0) { r = r.substr(13); size_t p = r.find(" for "); if (p != std::string::npos) r = r.substr(0, p);
            size_t sp = r.find(' '); if (sp != std::string::npos) g_acc[Trim(r.substr(sp + 1))].fumRec++; }
        return;
    }
    if (Cut(t, " sacked for ", a, b)) { g_acc[a].sacked++; if (b.compare(0, 2, "a ") == 0) g_acc[a].sackYds += abs(Yards(b.substr(2))); return; }
    if (t.compare(0, 16, "Interception by ") == 0) { std::string r = t.substr(16); size_t p = r.find(" for "); std::string who = Trim(p == std::string::npos ? r : r.substr(0, p));
        g_acc[who].intYds += p == std::string::npos ? 0 : Yards(r.substr(p + 5)); return; }   // the return (the pick itself is in "pass intercepted by")
    if (t.compare(0, 19, "Fumble recovered by") == 0) { std::string r = Trim(t.substr(19)); size_t p = r.find(" for "); if (p != std::string::npos) r = r.substr(0, p);
        size_t af = r.find(" after"); if (af != std::string::npos) r = r.substr(0, af); g_acc[Trim(r)].fumRec++; return; }
    if (Cut(t, " pass intercepted by ", a, b)) { size_t p = b.find(" for "); if (p != std::string::npos) b = Trim(b.substr(0, p)); g_acc[a].att++; g_acc[a].ints++; g_acc[b].defInt++; return; }
    if (Cut(t, " incomplete pass; intended for ", a, b)) { g_acc[a].att++; return; }
    if (Cut(t, " pass thrown away", a, b)) { g_acc[a].att++; return; }
    if (Cut(t, " pass dropped by ", a, b)) { g_acc[a].att++; g_acc[b].drops++; return; }
    if (t.find("2pt") != std::string::npos || t.find("2pt") != std::string::npos) return;
    if (Cut(t, " pass to ", a, b)) {   // "<qb> pass to <rec> for 23 yards" / "for a 23 yard TD" / "for 23" / "resulted in a safety"
        size_t p = b.find(" for "); size_t q = b.find(" resulted");
        std::string rec = Trim(b.substr(0, std::min(p, q))); int y = 0;
        if (p != std::string::npos) { std::string r = b.substr(p + 5); if (r.compare(0, 2, "a ") == 0) r = r.substr(2); y = Yards(r); }
        Acc& qb = g_acc[a]; Acc& wr = g_acc[rec];
        qb.att++; qb.comp++; qb.py += y; wr.rec++; wr.cy += y; if (td) { qb.ptd++; wr.ctd++; }
        return;
    }
    if (t.find(" yard rush by ") != std::string::npos || t.find("yd rush by ") != std::string::npos) {   // "-3 yard rush by X", "12yd rush by X"
        int y = Yards(t); size_t p = t.find("rush by "); std::string who = Trim(t.substr(p + 8)); size_t f = who.find(" for "); if (f != std::string::npos) who = Trim(who.substr(0, f));
        Acc& r = g_acc[who]; r.ratt++; r.ry += y; if (td) r.rtd++; return;
    }
    if (t.compare(0, 8, "Rush by ") == 0) { std::string who = t.substr(8); size_t f = who.find(" resulted"); if (f != std::string::npos) who = who.substr(0, f); g_acc[Trim(who)].ratt++; return; }
    if (Cut(t, " slides after ", a, b) || Cut(t, " slide after ", a, b)) { Acc& r = g_acc[a]; r.ratt++; r.ry += Yards(b); return; }
    if (Cut(t, " kneels", a, b)) { g_acc[a].kneel++; return; }
}

void Check(const char* when) {
    uint32_t b = ModGuestAlloc(32);
    for (int k = 0; k < 8; k++) WriteU32(b + 4 * k, 0);
    uint32_t r1 = ModGuestQuery("select count(*) into \x85 from 'FOGP'\n", {b});
    uint32_t r2 = ModGuestQuery("select count(*) into \x85 from 'EDGP'\n", {b + 4});
    uint32_t r3 = ModGuestQuery("select count(*) into \x85 from 'AGLP'\n", {b + 8});
    uint32_t r4 = ModGuestQuery("select sum('FOGP'.'ayag') into \x82 and sum('FOGP'.'ayug') into \x82 from 'FOGP'\n", {b + 12, b + 16});
    {   // every table of the match database: how many rows (which ones the game fills during a game)
        static const char* kT[] = {"EGIF", "DCGA", "GINF", "IGAM", "PGDE", "PGKI", "PGKP", "PGNG", "PGOF", "PGOL", "PGPE", "PGPI", "PLGA", "SCOS", "TSGA", "TSPR", "TSRD"};
        std::string line;
        for (auto* t : kT) {
            WriteU32(b + 28, 0);
            std::string q = std::string("select count(*) into \x85 from '") + t[3] + t[2] + t[1] + t[0] + "'\n";
            ModGuestQuery(q, {b + 28}); line += std::string(" ") + t + "=" + std::to_string(ReadU32(b + 28));
        }
        WriteU32(b + 20, 0); WriteU32(b + 24, 0);
        ModGuestQuery("select sum('AGST'.'yTst') into \x82 and sum('AGST'.'dt1s') into \x82 from 'AGST'\n", {b + 20, b + 24});
        fprintf(stderr, "[stats] %s: rows:%s  team total yards %d, first downs %d\n", when, line.c_str(), (int)ReadU32(b + 20), (int)ReadU32(b + 24));
    }
    fprintf(stderr, "[stats] %s: offence rows %u (rc %u), defence rows %u (rc %u), match players %u (rc %u), passing yds %d rushing yds %d (rc %u)\n",
            when, ReadU32(b), r1, ReadU32(b + 4), r2, ReadU32(b + 8), r3, (int)ReadU32(b + 12), (int)ReadU32(b + 16), r4);
}

// The name in a play line ("J.Allen", "J. Allen", "Josh Allen", "Allen") -> a player of one of the two teams.
const Pl* Who(const std::string& name, int home, int away) {
    auto norm = [](std::string x) { std::string o; for (char c : x) if (c != ' ' && c != '.' && c != '\'' && c != '-') o += (char)tolower((unsigned char)c); return o; };
    std::string n = norm(name);
    const Pl* byLast = nullptr; int lastHits = 0;
    for (int team : {home, away}) {
        auto it = g_players.find(team); if (it == g_players.end()) continue;
        for (auto& p : it->second) {
            std::string full = norm(p.first + p.last), ini = p.first.empty() ? norm(p.last) : norm(std::string(1, p.first[0]) + p.last);
            if (n == full || n == ini) return &p;
            if (n == norm(p.last)) { byLast = &p; lastHits++; }
        }
    }
    return lastHits == 1 ? byLast : nullptr;
}

void Capture(int homeScore, int awayScore) {
    (void)g_statsHookLinked;
    LoadPlayers();
    int homeId = g_home, awayId = g_away;
    if (homeId < 1 || homeId > 40 || awayId < 1 || awayId > 40) { fprintf(stderr, "[stats] this game's teams are not known (%d, %d)\n", homeId, awayId); return; }
    int slot = 0, team = 0, opp = 0, rung = 0; long long climb = 0;
    bool towers = TowersCurrent(slot, climb, team, opp, rung);
    std::string dir = g_modsDir + "/stats";
#ifdef _WIN32
    CreateDirectoryA(dir.c_str(), nullptr);
#endif
    FILE* f = fopen((dir + "/games.txt").c_str(), "ab");
    if (!f) return;
    fprintf(f, "G %lld %s %d %lld %d %d %d %d %d %s|%s\n", (long long)time(nullptr), towers ? "towers" : "playnow", slot, climb,
            homeId, homeScore, awayId, awayScore, towers ? team : 0, TowersTeamName(homeId).c_str(), TowersTeamName(awayId).c_str());
    int named = 0, unknown = 0;
    for (auto& [name, a] : g_acc) {
        if (name.empty()) continue;
        const Pl* p = Who(name, homeId, awayId);
        int tid = p ? p->team : 0, pos = p ? p->pos : -1;
        std::string first = p ? p->first : "-", last = p ? p->last : name;
        for (auto& ch : last) if (ch == ' ') ch = '_';
        if (first.empty()) first = "-";
        if (p) named++; else unknown++;
        fprintf(f, "P %d %d %d %d %d %d %d %d %d %d %d %d %d %s %s\n", tid, a.py, a.att, a.comp, a.ptd, a.ints, a.ry, a.ratt, a.rtd, a.cy, a.rec, a.ctd, pos, first.c_str(), last.c_str());
        fprintf(f, "X gsin=%d gasa=%d glfr=%d gcdr=%d sackyds=%d intyds=%d\n", a.defInt, a.sacked, a.fumRec, a.drops, a.sackYds, a.intYds);
        fprintf(stderr, "[stats] %s%s: pass %d/%d %d yds %d td %d int, rush %d for %d yds %d td, catch %d for %d yds %d td, sacked %d, picks %d\n", name.c_str(), p ? "" : " (not matched to a player)",
                a.comp, a.att, a.py, a.ptd, a.ints, a.ratt, a.ry, a.rtd, a.rec, a.cy, a.ctd, a.sacked, a.defInt);
    }
    fclose(f);
    fprintf(stderr, "[stats] game saved: %s %d, %s %d (%s, %d plays, %d players, %d names not matched)\n", TowersTeamName(homeId).c_str(), homeScore, TowersTeamName(awayId).c_str(), awayScore,
            towers ? "Towers" : "Play Now", g_playsCounted, named, unknown);
}
}   // namespace

void StatsPlayText(int kind, uint32_t play, const std::string& text) {
    if (text.empty()) return;
    std::lock_guard<std::mutex> l(g_m);
    auto it = g_playSeen.find(play);
    if (it != g_playSeen.end() && it->second != kind) return;   // the other writer already counted this play
    static std::map<uint32_t, std::string> last;   // the same play can be written again (redraws): count it once
    if (it != g_playSeen.end()) { if (last[play] != text) fprintf(stderr, "[play] %d #%u again: %s\n", kind, play, text.c_str()); last[play] = text; return; }
    g_playSeen[play] = kind; last[play] = text;
    fprintf(stderr, "[play] %d #%u: %s\n", kind, play, text.c_str());
    CountPlay(text); g_playsCounted++;
}

// A play event's message (stats_hook.cpp): for now, logged with its bytes (and the bytes behind anything that looks
// like a pointer), so the player and spot fields can be found.
void StatsPlayEvent(uint32_t msg) {
    if (msg < 0x10000 || msg >= 0xE0000000u) return;
    std::lock_guard<std::mutex> l(g_m);
    if (!g_inMatch) return;
    static int lines = 0; if (lines > 1500) return;
    int id = (int)((g_base[msg + 8] << 8) | g_base[msg + 9]);
    static const char* kN[] = {"", "", "END", "SNAP", "SNAP-GOT", "PASS", "CATCH", "PITCH", "PITCH-GOT", "PUNT", "PUNT-GOT", "11", "12", "KICKOFF-GOT", "FG", "15", "16", "BLOCK", "FUMBLE", "19", "20", "INT"};
    std::string nm = id < 22 ? kN[id] : id == 30 ? "TACKLE" : std::to_string(id);
    std::string hx; char b[16];
    for (int k = 0; k < 64; k++) { snprintf(b, sizeof b, "%02X", g_base[msg + k]); hx += b; if (k % 4 == 3) hx += ' '; }
    fprintf(stderr, "[event] %s (%d) msg %08X: %s\n", nm.c_str(), id, msg, hx.c_str()); lines++;
    for (int k = 12; k < 64; k += 4) {
        uint32_t v = ReadU32(msg + k);
        bool readable = false;
#ifdef _WIN32
        MEMORY_BASIC_INFORMATION mi;
        if (v >= 0x10000 && VirtualQuery(g_base + v, &mi, sizeof mi) && mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
            (uint8_t*)mi.BaseAddress + mi.RegionSize >= g_base + v + 48) readable = true;
#endif
        if (readable && (v < 0x88000000u || v >= 0x8A000000u)) {
            std::string h2; for (int j = 0; j < 48; j++) { snprintf(b, sizeof b, "%02X", g_base[v + j]); h2 += b; if (j % 4 == 3) h2 += ' '; }
            fprintf(stderr, "[event]    +%d -> %08X: %s\n", k, v, h2.c_str()); lines++;
        }
    }
}

// The game-state list: the AI coach's script reads its numbers (GETYARDSTOENDZONE = item 5, ...) from an int array:
// state = *( *(0x884C24A0) + 4 ), count at state+24, array at state+28. Watched ten times a second during a match and
// every change logged, to learn which items are the ball spot, down, possession ... (the base for our own stats).
static bool Readable(uint32_t a, uint32_t n) {
#ifdef _WIN32
    if (a < 0x10000 || a + n < a) return false;
    MEMORY_BASIC_INFORMATION mi;
    return VirtualQuery(g_base + a, &mi, sizeof mi) && mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
           (uint8_t*)mi.BaseAddress + mi.RegionSize >= g_base + a + n;
#else
    return false;
#endif
}
static void WatchState() {
    std::vector<int> last; int lines = 0;
    for (;;) {
#ifdef _WIN32
        Sleep(100);
#endif
        bool in; { std::lock_guard<std::mutex> l(g_m); in = g_inMatch; }
        if (!in) { last.clear(); continue; }
        static int tick = 0; bool say = (tick++ % 50) == 0 && lines < 8000;   // every 5 seconds: how far the chain gets
        uint32_t p = ReadU32(0x884C24A0);
        if (!p || !Readable(p + 4, 4)) { if (say) { fprintf(stderr, "[gs] coach object %08X (readable %d)\n", p, p ? (int)Readable(p + 4, 4) : 0); lines++; } continue; }
        uint32_t st = ReadU32(p + 4);
        if (!st || !Readable(st + 24, 8)) { if (say) { fprintf(stderr, "[gs] coach %08X: state %08X not readable\n", p, st); lines++; } continue; }
        uint32_t n = ReadU32(st + 24), arr = ReadU32(st + 28);
        if (n == 0 || n > 512 || !Readable(arr, n * 4)) { if (say) { fprintf(stderr, "[gs] state %08X: %u items at %08X (readable %d)\n", st, n, arr, n && n <= 512 ? (int)Readable(arr, n * 4) : 0); lines++; } continue; }
        std::vector<int> v(n); for (uint32_t i = 0; i < n; i++) v[i] = (int)ReadU32(arr + 4 * i);
        if (lines > 8000) continue;
        if (last.size() != v.size()) {
            std::string all; char b[24]; for (uint32_t i = 0; i < n; i++) { snprintf(b, sizeof b, " %u=%d", i, v[i]); all += b; }
            fprintf(stderr, "[gs] %u items:%s\n", n, all.c_str()); lines++;
        } else {
            std::string ch; char b[40];
            for (uint32_t i = 0; i < n; i++) if (v[i] != last[i]) { snprintf(b, sizeof b, " %u:%d>%d", i, last[i], v[i]); ch += b; }
            if (!ch.empty()) { fprintf(stderr, "[gs]%s\n", ch.c_str()); lines++; }
        }
        last = v;
    }
}

void StatsInit(const std::string& gameDir, const std::string& modsDir) {
    std::lock_guard<std::mutex> l(g_m); g_gameDir = gameDir; g_modsDir = modsDir;
    static bool started = false; if (!started) { started = true; std::thread(WatchState).detach(); }
}
void StatsMatchStart() { std::lock_guard<std::mutex> l(g_m); g_done = false; g_pending = false; g_wait = 0; g_inMatch = true; g_logLines = 0; g_qseen.clear(); g_lastGinf.clear(); g_acc.clear(); g_playSeen.clear(); g_playsCounted = 0; }
// The match setup's record (mod_hooks.cpp ModMatchTeams): team ids at +192 (home) and +200 (away).
void StatsMatchTeams(uint32_t rec) { std::lock_guard<std::mutex> l(g_m); g_home = (int)ReadU32(rec + 192); g_away = (int)ReadU32(rec + 200); fprintf(stderr, "[stats] match: team %d (home) vs team %d (away)\n", g_home, g_away); }

// Every database query (mod_hooks.cpp, before the Towers hook): the final score is read with
// select 'ELQG' into ? and 'CSHG' into ? and 'CSAG' into ? ... and is in place by the next query.
void StatsQuery(const std::string& t, size_t nargs, const std::function<uint32_t(size_t)>& get) {
    if (t_busy) return;
    std::lock_guard<std::mutex> l(g_m);
    if (g_modsDir.empty()) return;
    if (g_pending) {
        g_pending = false;
        bool ok = true;
        for (int i = 0; i < 3; i++) if (g_res[i] < 0x10000 || g_res[i] >= 0xE0000000u) ok = false;
        if (ok && !g_done) { g_done = true; g_final[0] = (int)ReadU32(g_res[1]); g_final[1] = (int)ReadU32(g_res[2]); g_wait = 1; }
    }
    if (g_wait > 0) {   // the game adds up the players' stats for its post-game screens: capture then
        bool totals = t.find("inner join 'AGLP'") != std::string::npos || t.find("'FOGP'") != std::string::npos || t.find("'EDGP'") != std::string::npos;
        if (totals || ++g_wait > 400) { g_wait = 0; t_busy = true; Capture(g_final[0], g_final[1]); t_busy = false; g_inMatch = false; }
    }
    if (nargs >= 3 && t.find("select 'ELQG' into ? and 'CSHG' into ? and 'CSAG' into ?") == 0) {
        for (int i = 0; i < 3; i++) g_res[i] = get(size_t(i));
        g_pending = true;
    }
}
