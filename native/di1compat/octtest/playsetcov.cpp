// Playset coverage scanner: every 1.0 playset's DataMap assets, actors, missions and zone keys against
// both extracts. Offline triage. Main thread.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "../base/lua_lex.hpp"
#include "../base/text.hpp"
#include "../formats/datamap.hpp"
#include "../formats/luachunk.hpp"
#include "../formats/luaconst.hpp"
#include "files.hpp"
#include "modes.hpp"
#include "run.hpp"

namespace octtest {
namespace {

namespace fs = std::filesystem;

using PathMap = std::unordered_map<std::string, std::vector<std::string>>;

// An extract's files and directories by lowercase basename; values are lowercase relative paths.
struct Index {
    fs::path root;
    PathMap files, dirs;
};

Index buildIndex(const fs::path& root)
{
    Index idx;
    idx.root = root;
    std::error_code ec;
    const fs::directory_options opts = fs::directory_options::skip_permission_denied;
    for (fs::recursive_directory_iterator it(root, opts, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::directory_entry& e = *it;
        std::error_code typeEc;
        const bool isDir = e.is_directory(typeEc);
        if (typeEc) continue;
        const std::string rel = text::lower(e.path().lexically_relative(root).generic_string());
        const std::string base = text::lower(e.path().filename().string());
        if (isDir) idx.dirs[base].push_back(rel);
        else idx.files[base].push_back(rel);
    }
    if (ec) fprintf(stderr, "playsetcov: index of %s stopped early: %s\n", root.string().c_str(), ec.message().c_str());
    return idx;
}

bool endsWithLower(const std::string& s, const char* suffix)
{
    const size_t n = strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

struct Entry {
    std::string type;                 // lowercase
    std::string path;                 // lowercase, '/' separators
    std::vector<std::string> fields;  // raw split on '|'
};

Entry splitEntry(const std::string& s)
{
    Entry e;
    size_t start = 0;
    while (true) {
        const size_t bar = s.find('|', start);
        e.fields.push_back(s.substr(start, bar == std::string::npos ? std::string::npos : bar - start));
        if (bar == std::string::npos) break;
        start = bar + 1;
    }
    e.type = text::lower(e.fields[0]);
    if (e.fields.size() > 1) {
        std::string p = e.fields[1];
        for (char& c : p) c = (c == '\\') ? '/' : c;
        e.path = text::lower(p);
    }
    return e;
}

std::string baseOf(const std::string& p)
{
    const size_t s = p.find_last_of('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

std::string topOf(const std::string& p)
{
    const size_t s = p.find('/');
    return s == std::string::npos ? p : p.substr(0, s);
}

std::vector<std::string> match(const PathMap& m, const std::string& key, const std::string& prefix)
{
    std::vector<std::string> out;
    const auto it = m.find(key);
    if (it == m.end()) return out;
    if (prefix.empty()) return it->second;
    for (const std::string& p : it->second)
        if (p.compare(0, prefix.size(), prefix) == 0) out.push_back(p);
    return out;
}

void appendTo(std::vector<std::string>& to, std::vector<std::string> add)
{
    to.insert(to.end(), std::make_move_iterator(add.begin()), std::make_move_iterator(add.end()));
}

struct SuffixType {
    const char* type;
    const char* ext;
};

// Entry types whose file is the path's basename with a fixed extension.
constexpr SuffixType kSuffixTypes[] = {
    {"dna", ".dnax"}, {"materialbundle", ".mtb"}, {"animtreeproject", ".animtreeproject"},
    {"behaviormap", ".bmx"}, {"apfile", ".ap"}, {"aitree", ""}, {"flashmov", ""}, {"fibersafefilecache", ""},
};

bool locateSpecial(const Index& idx, const Entry& e, std::vector<std::string>& out, bool& handled)
{
    handled = true;
    const std::string& t = e.type;
    const std::string& low = e.path;
    const std::string base = baseOf(low);
    const char* const kNotFiles[] = {"audio", "screen", "exploderpiececache", "actorcache"};
    for (const char* n : kNotFiles)
        if (t == n) { handled = false; return false; }
    if (t == "cho") { out = match(idx.dirs, base, "choreographies/"); return true; }
    if (t == "entity") { out = match(idx.dirs, base, topOf(low) + "/"); return true; }
    if (t == "script") {
        out = match(idx.files, base, "");
        if (!endsWithLower(base, ".sx")) appendTo(out, match(idx.files, base + ".sx", ""));
        return true;
    }
    if (t == "flashimg") {
        out = match(idx.dirs, base, "");
        for (const char* x : {".tbody", ".mtb", ".png", ".dds"}) appendTo(out, match(idx.files, base + x, ""));
        return true;
    }
    if (t == "expendables") { out = match(idx.files, base, "expendables_data/"); return true; }
    if (t == "gamedb") {
        const size_t a = low.find('/');
        const size_t b = a == std::string::npos ? a : low.find('/', a + 1);
        const bool hasPair = a != std::string::npos && b != std::string::npos;
        const bool three = hasPair && low.find('/', b + 1) == std::string::npos;
        if (three) out = match(idx.files, low.substr(b + 1), "gamedb/" + low.substr(a + 1, b - a - 1) + "/");
        return true;
    }
    if (t == "mission") {
        if (e.fields.size() >= 4) {
            const std::string name = text::lower(e.fields[1]) + "__missiongraph.lua";
            out = match(idx.files, name, "mission_data/" + text::lower(e.fields[3]) + "/");
        }
        return true;
    }
    handled = false;
    return false;
}

// The extract paths behind one DataMap entry; false for a type the scanner does not resolve as a file.
bool locate(const Index& idx, const Entry& e, std::vector<std::string>& out)
{
    out.clear();
    bool handled = false;
    const bool ok = locateSpecial(idx, e, out, handled);
    if (handled) return ok;
    const std::string base = baseOf(e.path);
    for (const SuffixType& s : kSuffixTypes) {
        if (e.type != s.type) continue;
        const bool hasExt = s.ext[0] != '\0' && endsWithLower(base, s.ext);
        out = match(idx.files, hasExt || s.ext[0] == '\0' ? base : base + s.ext, "");
        return true;
    }
    return false;
}

constexpr uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;
constexpr size_t kHashChunk = 1u << 20;

void foldBytes(uint64_t& h, const char* data, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        h ^= (unsigned char)data[i];
        h *= kFnvPrime;
    }
}

bool hashFile(const fs::path& file, uint64_t& h)
{
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    std::vector<char> buf(kHashChunk);
    while (in) {
        in.read(buf.data(), (std::streamsize)buf.size());
        const std::streamsize got = in.gcount();
        if (got > 0) foldBytes(h, buf.data(), (size_t)got);
    }
    return true;
}

// Content signature behind candidate paths: files by content, directories by their first .oct or entry list.
bool fingerprintAt(const fs::path& full, const std::string& rel, uint64_t& h)
{
    std::error_code ec;
    if (fs::is_regular_file(full, ec)) return hashFile(full, h);
    if (!fs::is_directory(full, ec)) return false;
    std::vector<std::string> names;
    for (fs::directory_iterator di(full, ec), end; !ec && di != end; di.increment(ec))
        names.push_back(text::lower(di->path().filename().string()));
    std::sort(names.begin(), names.end());
    for (const std::string& n : names) {
        if (endsWithLower(n, ".oct")) return hashFile(full / n, h);
    }
    const std::string joined = "DIR:" + rel + ":" + [&names] {
        std::string s;
        for (const std::string& n : names) s += n + "|";
        return s;
    }();
    foldBytes(h, joined.data(), joined.size());
    return true;
}

bool fingerprint(const Index& idx, const std::vector<std::string>& cands, uint64_t& hashOut)
{
    uint64_t h = kFnvOffset;
    bool any = false;
    for (const std::string& c : cands)
        if (fingerprintAt(idx.root / c, c, h)) any = true;
    hashOut = h;
    return any;
}

void collectChunkKeys(const luachunk::Value& v, int depth, std::set<std::string>& out)
{
    if (v.t != luachunk::Value::TAB || depth > 2) return;
    for (const auto& kv : *v.tab) {
        if (kv.first.t != luachunk::Value::STR) continue;   // array part: a list in the Lua dump
        out.insert(kv.first.s);
        if (kv.second.t == luachunk::Value::TAB) collectChunkKeys(kv.second, depth + 1, out);
    }
}

// Identifiers assigned inside one record table: the first three key levels, as collectChunkKeys walks.
void collectTextKeys(const std::string& t, const std::vector<lualex::Tok>& toks, size_t openAt, size_t endAt,
                     std::set<std::string>& out)
{
    int top = -1;
    for (const auto& tk : toks) {
        if (tk.kind != '{' || tk.at != openAt) continue;
        top = tk.depth;
        break;
    }
    if (top < 0) return;
    for (const auto& tk : toks) {
        if (tk.at < openAt) continue;
        if (tk.at >= endAt) break;
        const bool field = tk.kind == 'i' && tk.depth >= top + 1 && tk.depth <= top + 3;
        if (field && lualex::assignedAt(t, tk.at + tk.len)) out.insert(t.substr(tk.at, tk.len));
    }
}

// Keys of every 3.0 zone record and PlaysetProperties record (depth 2), from the zone list text.
std::set<std::string> keys30Of(const std::string& t30)
{
    std::set<std::string> out;
    const auto toks = lualex::tokens(t30);
    const auto zl = lualex::globalTable(t30, toks, "ZoneList");
    if (zl.first == std::string::npos) return out;
    for (const auto& e : lualex::tableEntries(t30, toks, zl.first)) {
        if (e.first != "Records") continue;
        const size_t recs = t30.find('{', e.second.first);
        if (recs == std::string::npos) continue;
        for (const auto& g : lualex::tableEntries(t30, toks, recs)) {
            const bool wanted = g.first == "Zones" || g.first == "PlaysetProperties";
            if (!wanted) continue;
            const size_t grp = t30.find('{', g.second.first);
            if (grp == std::string::npos) continue;
            for (const auto& r : lualex::tableEntries(t30, toks, grp)) {
                const size_t rec = t30.find('{', r.second.first);
                if (rec != std::string::npos) collectTextKeys(t30, toks, rec, r.second.second, out);
            }
        }
    }
    return out;
}

// Record names of a 3.0 *_actors.lua chunk (Data.Records[].Name).
void addActorNames(const std::string& chunk, std::set<std::string>& out)
{
    std::vector<luaconst::LooseTable> tabs;
    std::vector<std::pair<std::string, luaconst::LooseVal>> globals;
    std::string why;
    if (!luaconst::evalLoose(chunk, tabs, globals, &why)) {
        fprintf(stderr, "playsetcov: actors chunk failed: %s\n", why.c_str());
        return;
    }
    const luaconst::LooseVal* data = nullptr;
    for (const auto& g : globals)
        if (g.first == "Data") data = &g.second;
    if (!data || data->t != 't') return;
    const luaconst::LooseVal* recs = nullptr;
    for (const auto& kv : tabs[(size_t)data->tab].kv)
        if (kv.first.t == 's' && kv.first.s == "Records") recs = &kv.second;
    if (!recs || recs->t != 't') return;
    for (const auto& rkv : tabs[(size_t)recs->tab].kv) {
        if (rkv.second.t != 't') continue;
        for (const auto& f : tabs[(size_t)rkv.second.tab].kv) {
            const bool named = f.first.t == 's' && f.first.s == "Name" && f.second.t == 's';
            if (named) out.insert(text::lower(f.second.s));
        }
    }
}

// Every actor name 3.0 knows: its actor tables and the Actor records of its DataMaps.
std::set<std::string> actors30Of(const fs::path& core30)
{
    std::set<std::string> out;
    std::error_code ec;
    for (fs::directory_iterator it(core30, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::string name = text::lower(it->path().filename().string());
        if (endsWithLower(name, "_actors.lua")) addActorNames(slurp(it->path()), out);
    }
    for (fs::directory_iterator it(core30, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::string name = text::lower(it->path().filename().string());
        if (name.find("datamap") == std::string::npos || !endsWithLower(name, ".lua")) continue;
        datamap::DataMap m;
        if (!datamap::parse(slurp(it->path()), m)) continue;
        for (const auto& kv : m)
            if (kv.first.first == "actor") out.insert(kv.first.second);
    }
    return out;
}

struct TypeStat {
    size_t unique = 0, notResolvable = 0, dead = 0, only10 = 0, twinSame = 0, twinDiff = 0, only30 = 0;
};

struct PlaysetScan {
    std::string name;
    size_t zones = 0, entries = 0, unique = 0, actorsUnique = 0, missionsTotal = 0, missionsIn30 = 0;
    std::map<std::string, TypeStat> types;
    std::vector<std::string> only10, actorsMissing, keysMissing;
    std::map<std::string, size_t> only10Folders;
};

std::string folderOf(const Entry& e)
{
    if (e.fields.size() < 2) return "(none)";
    std::string p = e.fields[1];
    for (char& c : p) c = (c == '\\') ? '/' : c;
    if (p.find('/') == std::string::npos) return "(root)";
    return text::lower(topOf(p));
}

void scanMissions(const Index& i30, const std::set<std::string>& uniq, PlaysetScan& s)
{
    for (const std::string& raw : uniq) {
        const Entry e = splitEntry(raw);
        if (e.type != "mission") continue;
        ++s.missionsTotal;
        if (e.fields.size() < 4) continue;
        const std::string name = text::lower(e.fields[1]) + "__missiongraph.lua";
        const std::string top = "mission_data/" + text::lower(e.fields[3]) + "/";
        if (!match(i30.files, name, top).empty()) ++s.missionsIn30;
    }
}

void scanDatamap(const Index& i10, const Index& i30, const datamap::DataMap& dm, PlaysetScan& s)
{
    std::set<std::string> uniq, actors;
    size_t total = 0;
    for (const auto& kv : dm) {
        for (const std::string& f : kv.second.files) {
            ++total;
            uniq.insert(f);
        }
        if (kv.first.first == "actor") actors.insert(kv.first.second);
    }
    s.entries = total;
    s.unique = uniq.size();
    s.actorsUnique = actors.size();
    for (const std::string& a : actors) s.actorsMissing.push_back(a);   // filtered by caller
    for (const std::string& raw : uniq) {
        const Entry e = splitEntry(raw);
        TypeStat& st = s.types[e.type];
        ++st.unique;
        std::vector<std::string> c10, c30;
        if (!locate(i10, e, c10)) { ++st.notResolvable; continue; }
        locate(i30, e, c30);
        const bool has10 = !c10.empty(), has30 = !c30.empty();
        if (!has10 && !has30) { ++st.dead; continue; }
        if (!has30) {
            ++st.only10;
            s.only10.push_back(raw);
            ++s.only10Folders[folderOf(e)];
            continue;
        }
        if (!has10) { ++st.only30; continue; }
        uint64_t h10 = 0, h30 = 0;
        const bool v10 = fingerprint(i10, c10, h10), v30 = fingerprint(i30, c30, h30);
        if (v10 && v30 && h10 == h30) ++st.twinSame;
        else ++st.twinDiff;
    }
    scanMissions(i30, uniq, s);
}

template <typename Map>
std::vector<std::pair<std::string, size_t>> ranked(const Map& m)
{
    std::vector<std::pair<std::string, size_t>> v;
    for (const auto& kv : m) {
        const size_t n = kv.second;
        if (n > 0) v.push_back({kv.first, n});
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    return v;
}

std::vector<std::pair<std::string, size_t>> rankedTypes(const std::map<std::string, TypeStat>& types)
{
    std::map<std::string, size_t> m;
    for (const auto& kv : types) m[kv.first] = kv.second.only10;
    return ranked(m);
}

void printPlayset(const PlaysetScan& s, const std::set<std::string>& actors30, bool list)
{
    size_t same = 0, diff = 0, dead = 0;
    for (const auto& kv : s.types) {
        same += kv.second.twinSame;
        diff += kv.second.twinDiff;
        dead += kv.second.dead;
    }
    size_t missingActors = 0;
    for (const std::string& a : s.actorsMissing)
        if (!actors30.count(a)) ++missingActors;
    printf("%s: zones %zu, entries %zu, unique %zu, 1.0 only %zu, twin identical %zu, twin differs %zu, "
           "dead %zu, actors missing %zu/%zu, zone keys missing %zu, missions missing %zu/%zu\n",
           s.name.c_str(), s.zones, s.entries, s.unique, s.only10.size(), same, diff, dead, missingActors,
           s.actorsUnique, s.keysMissing.size(), s.missionsTotal - s.missionsIn30, s.missionsTotal);
    printf("  1.0-only types:");
    for (const auto& kv : rankedTypes(s.types)) printf(" %s %zu", kv.first.c_str(), kv.second);
    printf("\n  1.0-only folders:");
    for (const auto& kv : ranked(s.only10Folders)) printf(" %s %zu", kv.first.c_str(), kv.second);
    printf("\n  zone keys missing in 3.0:");
    for (const std::string& k : s.keysMissing) printf(" %s", k.c_str());
    printf("\n");
    if (!list) return;
    for (const std::string& e : s.only10) printf("  only10 %s\n", e.c_str());
    for (const std::string& a : s.actorsMissing)
        if (!actors30.count(a)) printf("  actor-missing %s\n", a.c_str());
}

struct Options {
    bool list = false;
    std::vector<std::string> want;   // lowercase playset names; empty: all
};

bool wanted(const Options& o, const std::string& name)
{
    if (o.want.empty()) return true;
    const std::string low = text::lower(name);
    return std::find(o.want.begin(), o.want.end(), low) != o.want.end();
}

// The 1.0 zone list chunk's ZoneList table; nil when it does not evaluate.
luachunk::Value zoneList10Of(const std::string& chunk10)
{
    try {
        const auto g = luachunk::eval(chunk10);
        const auto zl = g.find("ZoneList");
        if (zl != g.end()) return zl->second;
        fprintf(stderr, "playsetcov: 1.0 zone list has no ZoneList\n");
    } catch (const std::exception& e) {
        fprintf(stderr, "playsetcov: 1.0 zone list failed: %s\n", e.what());
    }
    return luachunk::Value();
}

// Every 1.0 playset's record table (name, value), alphabetical.
std::vector<std::pair<std::string, luachunk::Value>> playsetRecords10(const luachunk::Value& zl)
{
    std::vector<std::pair<std::string, luachunk::Value>> out;
    const luachunk::Value* recs = zl.get("Records");
    const luachunk::Value* pp = recs ? recs->get("PlaysetProperties") : nullptr;
    if (!pp || pp->t != luachunk::Value::TAB) return out;
    for (const auto& kv : *pp->tab)
        if (kv.first.t == luachunk::Value::STR) out.push_back({kv.first.s, kv.second});
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return out;
}

// The keys of one playset's records and its own zones in the 1.0 zone list.
std::set<std::string> zoneKeys10(const luachunk::Value& records, const std::string& ppName,
                                 const luachunk::Value& pp, size_t& zoneCount)
{
    std::set<std::string> keys;
    collectChunkKeys(pp, 0, keys);
    zoneCount = 0;
    const luachunk::Value* zones = records.get("Zones");
    if (!zones || zones->t != luachunk::Value::TAB) return keys;
    for (const auto& kv : *zones->tab) {
        if (kv.second.t != luachunk::Value::TAB) continue;
        const luachunk::Value* own = kv.second.get("PlaysetProperties");
        if (!own || own->t != luachunk::Value::STR || own->s != ppName) continue;
        ++zoneCount;
        collectChunkKeys(kv.second, 0, keys);
    }
    return keys;
}

}  // namespace

// --playsetcov: per-playset 1.0-only assets, twins, actors, missions and zone keys against both extracts.
int convertPlaysetCov(const Args& a)
{
    if (a.argc < 4) return kUsageError;
    const fs::path ext10 = a.argv[2], ext30 = a.argv[3];
    Options o;
    for (int i = 4; i < a.argc; ++i) {
        const std::string arg = a.argv[i];
        if (arg == "--list") o.list = true;
        else o.want.push_back(text::lower(arg));
    }
    const std::string chunk10 = slurp(ext10 / "startup2/gamedb/core/zonelist.lua");
    const std::string text30 = slurp(ext30 / "startup2/gamedb/core/zonelist.lua");
    const luachunk::Value zl10 = zoneList10Of(chunk10);
    const auto pp10 = playsetRecords10(zl10);
    if (pp10.empty()) {
        fprintf(stderr, "playsetcov: no 1.0 zone list under %s\n", ext10.string().c_str());
        return 1;
    }
    const luachunk::Value* recs = zl10.get("Records");
    const auto keys30 = keys30Of(text30);
    const Index i10 = buildIndex(ext10);
    const Index i30 = buildIndex(ext30);
    const std::set<std::string> actors30 = actors30Of(ext30 / "gamedb/core/core");
    for (const auto& [name, pp] : pp10) {
        const fs::path dmFile = ext10 / "gamedb/core/core" / (text::lower(name) + "datamap.lua");
        std::error_code ec;
        if (!fs::is_regular_file(dmFile, ec) || !wanted(o, name)) continue;
        datamap::DataMap dm;
        std::string why;
        if (!datamap::parse(slurp(dmFile), dm, &why)) {
            fprintf(stderr, "playsetcov: %s DataMap failed: %s\n", name.c_str(), why.c_str());
            continue;
        }
        PlaysetScan s;
        s.name = name;
        const auto keys = zoneKeys10(*recs, name, pp, s.zones);
        for (const std::string& k : keys)
            if (!keys30.count(k)) s.keysMissing.push_back(k);
        scanDatamap(i10, i30, dm, s);
        printPlayset(s, actors30, o.list);
    }
    return 0;
}

}  // namespace octtest
