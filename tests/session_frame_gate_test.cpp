#include "session_types.h"

#include <cstdio>

namespace {

using sutty::session::FrameSnapshot;
using sutty::session::SessionFrameGate;

bool CheckBool(const char* label, bool actual, bool expected)
{
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual ? 1 : 0,
                expected ? 1 : 0);
    return false;
}

bool CheckInt(const char* label, int actual, int expected)
{
    if (actual == expected) {
        return true;
    }
    std::printf("FAIL %s actual=%d expected=%d\n", label, actual, expected);
    return false;
}

FrameSnapshot MakeFrame(std::uint64_t generation, unsigned columns,
                        unsigned rows)
{
    FrameSnapshot frame;
    frame.generation = generation;
    frame.screen.cols = columns;
    frame.screen.rows = rows;
    return frame;
}

bool TestFrameGate()
{
    bool ok = true;
    SessionFrameGate gate;
    gate.Reset(80, 24);

    ok &= CheckBool("gate.initial", gate.Accept(MakeFrame(1, 80, 24)), true);
    ok &= CheckInt("gate.last_initial",
                   static_cast<int>(gate.last_generation()), 1);
    ok &= CheckBool("gate.same", gate.Accept(MakeFrame(1, 80, 24)), false);
    ok &= CheckBool("gate.zero", gate.Accept(MakeFrame(0, 80, 24)), false);
    ok &= CheckBool("gate.old", gate.Accept(MakeFrame(1, 80, 24)), false);
    ok &= CheckBool("gate.wrong_cols",
                    gate.Accept(MakeFrame(2, 81, 24)), false);
    ok &= CheckBool("gate.wrong_rows",
                    gate.Accept(MakeFrame(2, 80, 25)), false);
    ok &= CheckBool("gate.next", gate.Accept(MakeFrame(2, 80, 24)), true);
    ok &= CheckInt("gate.last_next", static_cast<int>(gate.last_generation()),
                   2);

    gate.Reset(100, 30);
    ok &= CheckInt("gate.reset_cols", static_cast<int>(gate.columns()), 100);
    ok &= CheckInt("gate.reset_rows", static_cast<int>(gate.rows()), 30);
    ok &= CheckBool("gate.reset_watermark",
                    gate.Accept(MakeFrame(2, 100, 30)), false);
    ok &= CheckBool("gate.reset_old_size",
                    gate.Accept(MakeFrame(3, 80, 24)), false);
    ok &= CheckBool("gate.reset_next",
                    gate.Accept(MakeFrame(3, 100, 30)), true);
    ok &= CheckInt("gate.last_reset",
                   static_cast<int>(gate.last_generation()), 3);

    SessionFrameGate empty;
    ok &= CheckBool("gate.empty", empty.Accept(MakeFrame(1, 80, 24)), false);
    return ok;
}

}  // namespace

int main()
{
    const bool ok = TestFrameGate();
    std::printf("session_frame_gate gate=%d exit=%d\n", ok ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
