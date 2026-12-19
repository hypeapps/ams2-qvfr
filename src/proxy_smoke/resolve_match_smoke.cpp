// --resolve-match: a build of another SHA256 takes a known build's table when the scan finds all of its values the same
// (resolve::MatchKnownBuild), on scans made up from the tables:
// - every value of a table as Ok: that table, by the exe's file name in any case; another file name: none;
// - one value other than the table's, or one item missing, ambiguous or blocked: none;
// - a Runtime item with the table's value among its candidates: that table; without it among them: none.
#include <cstdio>
#include <memory>
#include <string>

#include "resolve.h"

namespace {

using namespace qvfr::resolve;

int g_bad = 0;

void Check(bool ok, const char* what) {
    printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_bad;
}

void FromTable(const KnownBuild& b, Result& r) {
    r = Result{};
    for (size_t k = 0; k < b.count; ++k) {
        Item& it = r.items[(int)b.values[k].id];
        it.status = Status::Ok;
        it.value = b.values[k].value;
    }
}

bool SameTable(const KnownBuild* a, const KnownBuild& b) { return a && a->values == b.values; }

}  // namespace

int RunResolveMatch() {
    printf("Known builds by the scan's values (resolve::MatchKnownBuild)\n");
    size_t n = 0;
    const KnownBuild* builds = KnownBuilds(&n);
    Check(n > 0, "the mod has known builds");
    auto r = std::make_unique<Result>();
    for (size_t b = 0; b < n; ++b) {
        const KnownBuild& kb = builds[b];
        printf(" %s %.8s...\n", kb.file, kb.sha256);
        FromTable(kb, *r);
        Check(SameTable(MatchKnownBuild(kb.file, *r), kb), "every value of the table: its table");
        Check(SameTable(MatchKnownBuild("ams2avx.EXE", *r), kb), "the file name in another case: its table");
        Check(MatchKnownBuild("AMS2.exe", *r) == nullptr, "another file name: none");
        Check(SameTable(MatchKnownBuild("", *r), kb), "no file name: its table");

        const int first = (int)kb.values[0].id;
        r->items[first].value ^= 0x10;
        Check(MatchKnownBuild(kb.file, *r) == nullptr, "one value other than the table's: none");
        for (Status st : {Status::Missing, Status::Ambiguous, Status::Mismatch, Status::Blocked}) {
            FromTable(kb, *r);
            r->items[first].status = st;
            Check(MatchKnownBuild(kb.file, *r) == nullptr,
                  (std::string("one item ") + Name(st) + ": none").c_str());
        }

        FromTable(kb, *r);
        Item& picked = r->items[first];
        picked.status = Status::Runtime;
        picked.candidates = {picked.value + 8, picked.value};
        picked.value = 0;
        Check(SameTable(MatchKnownBuild(kb.file, *r), kb), "picked in the game, the table's value a candidate: its table");
        picked.candidates = {kb.values[0].value + 8, kb.values[0].value + 16};
        Check(MatchKnownBuild(kb.file, *r) == nullptr, "picked in the game, the table's value no candidate: none");
    }
    printf("Resolve match: %s\n", g_bad ? "FAIL" : "PASS");
    return g_bad ? 1 : 0;
}
