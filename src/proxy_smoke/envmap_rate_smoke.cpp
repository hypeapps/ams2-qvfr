// --envmap-rate: unit tests for qvfr::envmap::Rate and opposite-phase staggering with qvfr::mirrors::Rate.
#include <cstdio>
#include <string>

#include "envmap_rate.h"
#include "mirror_rate.h"

namespace {

int g_fail = 0;

void Check(bool ok, const char* msg) {
    printf("  %s: %s\n", ok ? "ok  " : "FAIL", msg);
    if (!ok) ++g_fail;
}

std::string RunEnvmap(qvfr::envmap::Rate& r, uint64_t from, int n) {
    std::string out;
    for (int i = 0; i < n; ++i) {
        const uint64_t f = from + (uint64_t)i;
        const bool g = r.Skip(qvfr::envmap::Task::Gather, f);
        const bool rec = r.Skip(qvfr::envmap::Task::Record, f);
        const bool p1 = r.Skip(qvfr::envmap::Task::Play, f);
        const bool p2 = r.Skip(qvfr::envmap::Task::Play, f);  // AMS2 runs CFinishDynEnvMapRender x2
        if (g != rec || g != p1 || g != p2) return "MISMATCH";
        out.push_back(g ? '.' : 'D');
    }
    return out;
}

}  // namespace

int RunEnvmapRate() {
    g_fail = 0;
    printf("Envmap rate smoke (--envmap-rate)\n");

    Check(qvfr::envmap::TaskOf("CDynEnvMapGather") == qvfr::envmap::Task::Gather &&
              qvfr::envmap::TaskOf("CDynEnvMapRender") == qvfr::envmap::Task::Record &&
              qvfr::envmap::TaskOf("CFinishDynEnvMapRender") == qvfr::envmap::Task::Play &&
              qvfr::envmap::TaskOf("CPhase1Render") == qvfr::envmap::Task::None,
          "TaskOf classifies the three dynamic envmap tasks");

    qvfr::envmap::Rate r;
    Check(!r.On() && r.Every() == 1, "default is every 1 (off)");
    Check(RunEnvmap(r, 1, 6) == "DDDDDD", "every=1 draws every frame");

    r.Set(2);
    r.Restart();
    Check(r.On() && RunEnvmap(r, 10, 8) == "D.D.D.D.", "every=2 alternates D.D.D.D. across Gather/Record/2xPlay");
    Check(r.kept.load() == 4 && r.skipped.load() == 4, "every=2 kept/skipped counts match");

    // Gap > kMaxEvery (menu/loading) forces draw on first resumed frame.
    Check(RunEnvmap(r, 30, 4) == "D.D.", "gap > kMaxEvery draws on first resumed frame");

    // Restart forces draw on next frame.
    r.Restart();
    Check(RunEnvmap(r, 34, 4) == "D.D.", "Restart draws on next frame");

    // Out-of-range clamped in Rate::Set.
    r.Set(99);
    Check(r.Every() == qvfr::envmap::kMaxEvery, "Set(99) clamps to kMaxEvery (4)");
    r.Restart();
    Check(RunEnvmap(r, 100, 8) == "D...D...", "every=4 draws 1 of 4 frames");

    // Opposite-phase staggering: Order A (mirrors runs BEFORE envmap on each frame).
    {
        qvfr::mirrors::Rate m;
        qvfr::envmap::Rate e;
        m.Set(2);
        e.Set(2);
        m.Restart();
        e.Restart();
        std::string ms, es;
        for (uint64_t f = 1; f <= 10; ++f) {
            const bool mSkip = m.Skip(qvfr::mirrors::Task::Gather, f);
            m.Skip(qvfr::mirrors::Task::Record, f);
            m.Skip(qvfr::mirrors::Task::Play, f);
            const bool eSkip = e.Skip(qvfr::envmap::Task::Gather, f, true, m.SkippedOn(f));
            e.Skip(qvfr::envmap::Task::Record, f, true, m.SkippedOn(f));
            e.Skip(qvfr::envmap::Task::Play, f, true, m.SkippedOn(f));
            ms.push_back(mSkip ? '.' : 'M');
            es.push_back(eSkip ? '.' : 'E');
        }
        // Frame 1 populates both (M+E); frames 2..10 strictly alternate so M and E never land on the same frame.
        bool overlap = false;
        for (size_t i = 1; i < ms.size(); ++i)
            if (ms[i] == 'M' && es[i] == 'E') overlap = true;
        Check(!overlap && ms == "M.M.M.M.M." && es == "EE.E.E.E.E",
              "stagger (mirrors before envmap): opposite phase after frame 1");
    }

    // Opposite-phase staggering: Order B (envmap runs BEFORE mirrors on each frame).
    {
        qvfr::mirrors::Rate m;
        qvfr::envmap::Rate e;
        m.Set(2);
        e.Set(2);
        m.Restart();
        e.Restart();
        std::string ms, es;
        for (uint64_t f = 1; f <= 10; ++f) {
            const bool eSkip = e.Skip(qvfr::envmap::Task::Gather, f, true, m.SkippedOn(f));
            e.Skip(qvfr::envmap::Task::Record, f, true, m.SkippedOn(f));
            e.Skip(qvfr::envmap::Task::Play, f, true, m.SkippedOn(f));
            const bool mSkip = m.Skip(qvfr::mirrors::Task::Gather, f);
            m.Skip(qvfr::mirrors::Task::Record, f);
            m.Skip(qvfr::mirrors::Task::Play, f);
            ms.push_back(mSkip ? '.' : 'M');
            es.push_back(eSkip ? '.' : 'E');
        }
        bool overlap = false;
        for (size_t i = 1; i < ms.size(); ++i)
            if (ms[i] == 'M' && es[i] == 'E') overlap = true;
        Check(!overlap && ms == "M.M.M.M.M." && es == "EE.E.E.E.E",
              "stagger (envmap before mirrors): opposite phase after frame 1");
    }

    // Mirrors stop running after frame 2: stagger falls back cleanly and envmap never freezes.
    {
        qvfr::mirrors::Rate m;
        qvfr::envmap::Rate e;
        m.Set(2);
        e.Set(2);
        m.Restart();
        e.Restart();
        std::string es;
        for (uint64_t f = 1; f <= 10; ++f) {
            if (f <= 2) {
                m.Skip(qvfr::mirrors::Task::Gather, f);
                m.Skip(qvfr::mirrors::Task::Record, f);
                m.Skip(qvfr::mirrors::Task::Play, f);
            }
            const bool eSkip = e.Skip(qvfr::envmap::Task::Gather, f, m.ActiveOn(f), m.SkippedOn(f));
            es.push_back(eSkip ? '.' : 'E');
        }
        Check(es.find("..") == std::string::npos && es.find('E', 4) != std::string::npos,
              "stagger fallback: envmap keeps alternating if mirror tasks stop running");
    }

    printf("envmap-rate smoke: %s (%d failures)\n", g_fail ? "FAIL" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
