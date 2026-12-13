#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>

#include "arcturus-engine/command.hpp"
#include "arcturus-engine/fake_gpu.hpp"
#include "arcturus-engine/render.hpp"
#include "test.hpp"

using arcturus::engine::FakeGpu;

// HM_DRAWSTATE_EQUIV (DRAW-STATE-PLAN.md A0): each test runs twice, every fake GPU recording the state each draw
// found, and the two runs' draws must be the same, GPU by GPU, draw by draw, register by register. "same" runs it the
// same way twice (the baseline: the harness itself and the tests' determinism); "regroup" runs it the second time with
// each draw's state moved into draw-state groups by the fake (FakeGpu::Harness::regroup).
// "plugin" runs it the second time with the plug-in's own draw-state groups on (render::setDrawState 1, DRAW-STATE-PLAN.md
// A1, A4), "plugin-dirty" with every group marked dirty (2), "plugin-sysmem" with groups in sysmem passes alone (3, A1's
// reach): the first run writes every draw's state directly.
int main(int argc, char** argv) {
    const char* equiv = getenv("HM_DRAWSTATE_EQUIV");
    const bool twice = equiv != nullptr && *equiv != '\0';
    const bool regroup = twice && strcmp(equiv, "regroup") == 0;
    const uint32_t plugin = !twice                                ? 0u
                            : strcmp(equiv, "plugin") == 0        ? 1u
                            : strcmp(equiv, "plugin-dirty") == 0  ? 2u
                            : strcmp(equiv, "plugin-sysmem") == 0 ? 3u
                                                                  : 0u;
    // "bindings" (A2): both runs with the groups as the plug-in has them (1), the first with the bindings kept, named and
    // described a draw as before (gBindingsOnce off), the second once a command buffer
    const bool bindings = twice && strcmp(equiv, "bindings") == 0;
    if (twice && !regroup && !bindings && plugin == 0 && strcmp(equiv, "same") != 0) {
        std::fprintf(stderr, "HM_DRAWSTATE_EQUIV=%s: same, regroup, plugin, plugin-dirty, plugin-sysmem or bindings\n", equiv);
        return 2;
    }
    static std::deque<FakeGpu::Harness> harnesses;   // kept to the end: a GPU outliving its test hands its draws over here
    int ran = 0;
    size_t gpus = 0, draws = 0;
    uint64_t groups = 0;
    for (const test::Case& c : test::cases()) {
        if (argc > 1 && strstr(c.name, argv[1]) == nullptr) {
            continue;
        }
        int before = test::failures();
        if (!twice) {
            c.run();
        } else {
            FakeGpu::Harness& first = harnesses.emplace_back();
            arcturus::engine::render::setDrawState(bindings ? 1u : 0u);
            arcturus::engine::gBindingsOnce.store(!bindings);
            FakeGpu::setHarness(&first);
            c.run();
            FakeGpu::Harness& second = harnesses.emplace_back();
            second.regroup = regroup;
            arcturus::engine::render::setDrawState(bindings ? 1u : plugin);
            arcturus::engine::gBindingsOnce.store(true);
            FakeGpu::setHarness(&second);
            c.run();
            FakeGpu::setHarness(nullptr);
            arcturus::engine::render::setDrawState(0);
            {
                const auto a = first.gpus(), b = second.gpus();
                const std::string d = FakeGpu::compareDraws(a, b);
                if (!d.empty()) {
                    std::fprintf(stderr, "  FAIL draw-state equivalence: %s\n", d.c_str());
                    test::failures()++;
                }
                gpus += a.size();
                for (const auto& g : a) draws += g.size();
                groups += second.groupsRun;
            }
            // (a test's draws are some megabytes: the suite's would not fit)
            for (FakeGpu::Harness* h : {&first, &second}) {
                for (auto& g : h->done) std::vector<FakeGpu::DrawSnapshot>().swap(g);
                for (FakeGpu* g : h->live) {
                    if (g != nullptr) g->recordDraws(false);
                }
            }
        }
        std::printf("%s %s\n", test::failures() == before ? "ok  " : "FAIL", c.name);
        ran++;
    }
    if (twice) {
        std::printf("draw-state equivalence (%s): %zu draws on %zu GPUs compared; the second run ran %llu group blocks\n", equiv, draws, gpus,
                    (unsigned long long)groups);
    }
    std::printf("%d tests, %d failed checks\n", ran, test::failures());
    return test::failures() == 0 ? 0 : 1;
}
