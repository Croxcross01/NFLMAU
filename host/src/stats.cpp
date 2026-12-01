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

bool TowersCurrent(int& slot, long long& climb, int& team, int& opp, int& rung);   // towers.cpp
std::string TowersTeamName(int id);
uint32_t ModGuestQuery(const std::string& text, std::initializer_list<uint32_t> args);   // mod_hooks.cpp
uint32_t ModGuestQueryV(const std::string& text, const std::vector<uint32_t>& args);
uint32_t ModGuestAlloc(uint32_t n);
bool ReadOriginalEntry(const std::string& path, uint32_t entry, std::vector<uint8_t>& out);   // playbook_gen.cpp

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

void Capture(int homeScore, int awayScore) {
    LoadPlayers();
    uint32_t buf = ModGuestAlloc(64);
    int homeId = g_home, awayId = g_away;
    if (homeId < 1 || homeId > 40 || awayId < 1 || awayId > 40) { fprintf(stderr, "[stats] this game's teams are not known (%d, %d)\n", homeId, awayId); return; }
    // offence (PGOF) and defence (PGDE), every field, for every player of the two teams
    static const char* kO[] = {"gaat", "gcca", "gasa", "gaya", "gcya", "guya", "gacb", "gacc", "gcyc", "gafd", "gatd", "gctd", "gutd", "guyh", "gacm", "gain", "gc2p", "gu2p", "gcdr", "guat", "gubt", "gufu", "gu2y"};
    static const char* kD[] = {"gsca", "glsa", "gdta", "gdpd", "glff", "gdbh", "glsk", "glbl", "gdtl", "gsin", "glfr", "glhs", "gdat", "glft", "gsit", "glfy", "gsiy"};
    auto Rev = [](const char* f) { return std::string{f[3], f[2], f[1], f[0]}; };
    auto Build = [&](const char* const* fs, int n, const char* table) {
        std::string q = "select ";
        for (int k = 0; k < n; k++) q += std::string(k ? " and '" : "'") + Rev(fs[k]) + "' into \x82";
        return q + " from '" + table + "' where 'DIGP' = \x85\n";
    };
    const int nO = sizeof kO / sizeof *kO, nD = sizeof kD / sizeof *kD;
    std::string qO = Build(kO, nO, "FOGP"), qD = Build(kD, nD, "EDGP");
    uint32_t out = ModGuestAlloc(4 * 32);
    auto Ask = [&](const std::string& q, int n, uint32_t id, int* v) {
        for (int k = 0; k < n; k++) WriteU32(out + 4 * k, 0);
        std::vector<uint32_t> a; for (int k = 0; k < n; k++) a.push_back(out + 4 * k); a.push_back(id);
        uint32_t rc = 0;
        rc = ModGuestQueryV(q, a);
        for (int k = 0; k < n; k++) v[k] = (int)ReadU32(out + 4 * k);
        return rc;
    };
    struct Row { const Pl* p; int o[32], d[32]; };
    std::vector<Row> rows; int firstRc = -1;
    for (int team : {homeId, awayId}) {
        auto it = g_players.find(team); if (it == g_players.end()) continue;
        for (auto& p : it->second) {
            Row r{&p, {}, {}};
            uint32_t rc = Ask(qO, nO, p.id, r.o); Ask(qD, nD, p.id, r.d);
            if (firstRc < 0) firstRc = (int)rc;
            bool any = false; for (int k = 0; k < nO; k++) any |= r.o[k] != 0; for (int k = 0; k < nD; k++) any |= r.d[k] != 0;
            if (any) rows.push_back(r);
        }
    }
    fprintf(stderr, "[stats] asked about %d + %d players (first answer code %d)\n", (int)(g_players.count(homeId) ? g_players[homeId].size() : 0), (int)(g_players.count(awayId) ? g_players[awayId].size() : 0), firstRc);
    auto O = [&](const Row& r, const char* f) { for (int k = 0; k < nO; k++) if (!strcmp(kO[k], f)) return r.o[k]; return 0; };
    auto D = [&](const Row& r, const char* f) { for (int k = 0; k < nD; k++) if (!strcmp(kD[k], f)) return r.d[k]; return 0; };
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
    for (auto& r : rows) {
        // P: the offence line the Stats page reads (pass yds, att, comp, td, int, rush yds, att, td, rec yds, rec, td)
        fprintf(f, "P %d %d %d %d %d %d %d %d %d %d %d %d %d %s %s\n", r.p->team, O(r, "gaya"), O(r, "gaat"), O(r, "gacc"), O(r, "gatd"), O(r, "gain"),
                O(r, "guya"), O(r, "guat"), O(r, "gutd"), O(r, "gcya"), O(r, "gcca"), O(r, "gctd"), r.p->pos, r.p->first.empty() ? "-" : r.p->first.c_str(), r.p->last.empty() ? "-" : r.p->last.c_str());
        // X: every field, offence then defence, as name=value (for the Stats page's extra columns)
        fprintf(f, "X");
        for (int k = 0; k < nO; k++) if (r.o[k]) fprintf(f, " %s=%d", kO[k], r.o[k]);
        for (int k = 0; k < nD; k++) if (r.d[k]) fprintf(f, " %s=%d", kD[k], r.d[k]);
        fprintf(f, "\n");
        std::string raw; char b[24];
        for (int k = 0; k < nO; k++) if (r.o[k]) { snprintf(b, sizeof b, " %s=%d", kO[k], r.o[k]); raw += b; }
        for (int k = 0; k < nD; k++) if (r.d[k]) { snprintf(b, sizeof b, " %s=%d", kD[k], r.d[k]); raw += b; }
        fprintf(stderr, "[stats] %s %s:%s\n", r.p->first.c_str(), r.p->last.c_str(), raw.c_str());
    }
    fclose(f);
    fprintf(stderr, "[stats] game saved: %s %d, %s %d (%s, %zu players with stats)\n", TowersTeamName(homeId).c_str(), homeScore, TowersTeamName(awayId).c_str(), awayScore, towers ? "Towers" : "Play Now", rows.size());
}
}   // namespace

void StatsInit(const std::string& gameDir, const std::string& modsDir) { std::lock_guard<std::mutex> l(g_m); g_gameDir = gameDir; g_modsDir = modsDir; }
void StatsMatchStart() { std::lock_guard<std::mutex> l(g_m); g_done = false; g_pending = false; g_wait = 0; g_inMatch = true; g_logLines = 0; g_qseen.clear(); g_lastGinf.clear(); }
// The match setup's record (mod_hooks.cpp ModMatchTeams): team ids at +192 (home) and +200 (away).
void StatsMatchTeams(uint32_t rec) { std::lock_guard<std::mutex> l(g_m); g_home = (int)ReadU32(rec + 192); g_away = (int)ReadU32(rec + 200); fprintf(stderr, "[stats] match: team %d (home) vs team %d (away)\n", g_home, g_away); }

// Every database query (mod_hooks.cpp, before the Towers hook): the final score is read with
// select 'ELQG' into ? and 'CSHG' into ? and 'CSAG' into ? ... and is in place by the next query.
void StatsQuery(const std::string& t, size_t nargs, const std::function<uint32_t(size_t)>& get) {
    if (t_busy) return;
    std::lock_guard<std::mutex> l(g_m);
    if (g_modsDir.empty()) return;
    // Play-by-play recorder (to build the game's own stat tracking from): during a match, every new kind of query once,
    // every write to the game's tables with its values, and the game state (GINF) whenever it changes.
    if (g_inMatch && g_logLines < 4000) {
        int& seen = g_qseen[t];
        if (!seen++) { fprintf(stderr, "[play] query: %s\n", t.substr(0, 400).c_str()); g_logLines++; }
        if (t.compare(0, 7, "update ") == 0 || t.compare(0, 7, "insert ") == 0) {
            std::string v;
            for (size_t i = 0; i < nargs && i < 16; i++) { char b[24]; snprintf(b, sizeof b, " %d", (int)get(i)); v += b; }
            fprintf(stderr, "[play] write: %s |%s\n", t.substr(0, 200).c_str(), v.c_str()); g_logLines++;
        }
        if (++g_qn % 20 == 0) {
            static uint32_t b = 0; if (!b) b = ModGuestAlloc(64);
            static const char* kG[] = {"GDOW", "GYTG", "GLPS", "GQTR", "GTIM", "GHSC", "GASC", "GPIN", "GSCR", "GFOT", "GPTY", "GPTg", "GWPG", "GQLE", "GPSB", "GSKL"};
            std::string q = "select ";
            for (int k = 0; k < 16; k++) { const char* f = kG[k]; q += std::string(k ? " and '" : "'") + f[3] + f[2] + f[1] + f[0] + "' into \x85"; }
            q += " from 'FNIG'\n";
            std::vector<uint32_t> a; for (int k = 0; k < 16; k++) { WriteU32(b + 4 * k, 0); a.push_back(b + 4 * k); }
            t_busy = true; ModGuestQueryV(q, a); t_busy = false;
            std::string st; for (int k = 0; k < 16; k++) { char x[24]; snprintf(x, sizeof x, " %s=%d", kG[k], (int)ReadU32(b + 4 * k)); st += x; }
            if (st != g_lastGinf) { g_lastGinf = st; fprintf(stderr, "[play] game:%s\n", st.c_str()); g_logLines++; }
        }
    }
    if (g_pending) {
        g_pending = false;
        bool ok = true;
        for (int i = 0; i < 3; i++) if (g_res[i] < 0x10000 || g_res[i] >= 0xE0000000u) ok = false;
        if (ok && !g_done) { g_done = true; g_final[0] = (int)ReadU32(g_res[1]); g_final[1] = (int)ReadU32(g_res[2]); g_wait = 1; t_busy = true; Check("at the final score"); t_busy = false; }
    }
    if (g_wait > 0) {   // the game adds up the players' stats for its post-game screens: capture then
        bool totals = t.find("inner join 'AGLP'") != std::string::npos || t.find("'FOGP'") != std::string::npos || t.find("'EDGP'") != std::string::npos;
        if (totals || ++g_wait > 400) { g_wait = 0; t_busy = true; Check(totals ? "at the post-game totals" : "400 queries after the final score"); Capture(g_final[0], g_final[1]); t_busy = false; g_inMatch = false; }
    }
    if (nargs >= 3 && t.find("select 'ELQG' into ? and 'CSHG' into ? and 'CSAG' into ?") == 0) {
        for (int i = 0; i < 3; i++) g_res[i] = get(size_t(i));
        g_pending = true;
    }
}
