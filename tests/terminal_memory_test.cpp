#include "screen_model.h"

#include <cstdio>
#include <cstddef>
#include <string>
#include <string_view>

namespace {

using sutty::terminal::ScreenModel;
using sutty::terminal::ScrollbackStats;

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

bool FeedLongLines(ScreenModel& model, std::size_t count, const char* label)
{
    std::string batch;
    batch.reserve(count * 202u);
    for (std::size_t i = 0; i < count; ++i) {
        batch.append(200u, 'x');
        batch.append("\r\n");
    }
    sutty::terminal::TerminalError error;
    if (!model.Feed(batch, &error)) {
        std::printf("FAIL %s feed code=%ls detail=%ls\n", label,
                    sutty::terminal::TerminalErrorCodeName(error.code),
                    error.detail.c_str());
        return false;
    }
    return true;
}

}  // namespace

int main()
{
    bool ok = true;
    constexpr std::size_t kBudget = 8u * 1024u * 1024u;
    ScreenModel model(2, 200);

    // 5,000 visible-width rows of 200 ASCII columns. The exact history count
    // is capped; the important invariant is the retained-byte budget.
    ok &= FeedLongLines(model, 5100, "initial");
    const ScrollbackStats initial = model.scrollback_stats();
    ok &= CheckInt("memory.initial.lines", static_cast<int>(initial.lines), 5000);
    ok &= CheckBool("memory.initial.budget", initial.bytes <= kBudget, true);
    ok &= CheckBool("memory.initial.pushes", initial.total_pushes >= 5000, true);

    // Incremental growth must not grow the retained history without bound.
    ok &= FeedLongLines(model, 1000, "incremental");
    const ScrollbackStats incremental = model.scrollback_stats();
    ok &= CheckInt("memory.incremental.lines", static_cast<int>(incremental.lines), 5000);
    ok &= CheckBool("memory.incremental.budget", incremental.bytes <= kBudget, true);
    ok &= CheckBool("memory.incremental.evictions",
                    incremental.evictions > initial.evictions, true);

    // A lower configured limit evicts immediately and remains bounded.
    ok &= CheckBool("memory.limits", model.SetScrollbackLimits(1000, 1024u * 1024u, nullptr),
                    true);
    const ScrollbackStats limited = model.scrollback_stats();
    ok &= CheckBool("memory.limited.lines", limited.lines <= 1000, true);
    ok &= CheckBool("memory.limited.budget", limited.bytes <= 1024u * 1024u, true);

    ok &= CheckBool("memory.clear", model.ClearScrollback(nullptr), true);
    const ScrollbackStats cleared = model.scrollback_stats();
    ok &= CheckInt("memory.clear.lines", static_cast<int>(cleared.lines), 0);
    ok &= CheckInt("memory.clear.bytes", static_cast<int>(cleared.bytes), 0);

    if (ok) {
        std::printf("terminal_memory lines=%zu bytes=%zu pushes=%llu evictions=%llu "
                    "limit=1 incremental=1 custom=1 clear=1 exit=0\n",
                    initial.lines, initial.bytes,
                    static_cast<unsigned long long>(initial.total_pushes),
                    static_cast<unsigned long long>(initial.evictions));
        return 0;
    }

    std::printf("terminal_memory exit=1\n");
    return 1;
}
