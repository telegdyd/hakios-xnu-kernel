#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>

#include "hakios-metal/fake_gpu.hpp"
#include "test.hpp"

using hakios::metal::FakeGpu;

// HM_DRAWSTATE_EQUIV (DRAW-STATE-PLAN.md A0): each test runs twice, every fake GPU recording the state each draw
// found, and the two runs' draws must be the same, GPU by GPU, draw by draw, register by register. "same" runs it the
// same way twice (the baseline: the harness itself and the tests' determinism); "regroup" runs it the second time with
// each draw's state moved into draw-state groups by the fake (FakeGpu::Harness::regroup).
int main(int argc, char** argv) {
    const char* equiv = getenv("HM_DRAWSTATE_EQUIV");
    const bool twice = equiv != nullptr && *equiv != '\0';
    const bool regroup = twice && strcmp(equiv, "regroup") == 0;
    if (twice && !regroup && strcmp(equiv, "same") != 0) {
        std::fprintf(stderr, "HM_DRAWSTATE_EQUIV=%s: same or regroup\n", equiv);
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
            FakeGpu::setHarness(&first);
            c.run();
            FakeGpu::Harness& second = harnesses.emplace_back();
            second.regroup = regroup;
            FakeGpu::setHarness(&second);
            c.run();
            FakeGpu::setHarness(nullptr);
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
