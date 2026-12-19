#include "selection_text.h"
#include "word_classifier.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

using sutty::terminal::Cell;
using sutty::terminal::ScreenSnapshot;

namespace {

void AddCell(ScreenSnapshot* screen, std::wstring cluster,
             std::uint8_t width = 1) {
    Cell cell;
    cell.cluster = std::move(cluster);
    cell.width_cells = width;
    screen->lines[0].cells.push_back(std::move(cell));
}

ScreenSnapshot MakeScreen(unsigned columns, const wchar_t* text) {
    ScreenSnapshot screen;
    screen.cols = columns;
    screen.rows = 1;
    screen.lines.resize(1);
    for (unsigned index = 0; text[index] != L'\0'; ++index) {
        AddCell(&screen, std::wstring(1, text[index]));
    }
    return screen;
}

bool ExpectRange(const ScreenSnapshot& screen, unsigned column, unsigned first,
                 unsigned last) {
    sutty::app::WordRange range{999, 999};
    if (!sutty::app::FindWordRange(screen, 0, column, sutty::app::IsWordCell,
                                   &range)) {
        return false;
    }
    return range.first_column == first && range.last_column == last;
}

bool ExpectSeparator(const ScreenSnapshot& screen, unsigned column) {
    return ExpectRange(screen, column, column, column);
}

bool TestWords() {
    const ScreenSnapshot ascii = MakeScreen(15, L"foo_bar baz-qux");
    if (!ExpectRange(ascii, 2, 0, 6)) {
        return false;
    }
    if (!ExpectRange(ascii, 8, 8, 10)) {
        return false;
    }
    if (!ExpectSeparator(ascii, 11)) {
        return false;
    }
    if (!ExpectRange(ascii, 14, 12, 14)) {
        return false;
    }

    ScreenSnapshot wide;
    wide.cols = 6;
    wide.rows = 1;
    wide.lines.resize(1);
    AddCell(&wide, L"中", 2);
    AddCell(&wide, L"", 0);
    AddCell(&wide, L"文", 2);
    AddCell(&wide, L"", 0);
    AddCell(&wide, L"，");
    AddCell(&wide, L" ");
    if (!ExpectRange(wide, 1, 0, 3)) {
        return false;
    }
    if (!ExpectSeparator(wide, 4)) {
        return false;
    }
    if (!ExpectSeparator(wide, 5)) {
        return false;
    }

    ScreenSnapshot combining;
    combining.cols = 3;
    combining.rows = 1;
    combining.lines.resize(1);
    AddCell(&combining, L"e\u0301");
    AddCell(&combining, L"x");
    AddCell(&combining, L" ");
    if (!ExpectRange(combining, 1, 0, 1)) {
        return false;
    }

    ScreenSnapshot blank;
    blank.cols = 2;
    blank.rows = 1;
    blank.lines.resize(1);
    AddCell(&blank, L" ");
    AddCell(&blank, L"a");
    if (!ExpectSeparator(blank, 0)) {
        return false;
    }
    if (!ExpectRange(blank, 1, 1, 1)) {
        return false;
    }

    ScreenSnapshot astral;
    astral.cols = 5;
    astral.rows = 1;
    astral.lines.resize(1);
    AddCell(&astral, L"a");
    AddCell(&astral, L"\xD801\xDC00");
    AddCell(&astral, L"b");
    AddCell(&astral, L"\xD83D\xDE00", 2);
    AddCell(&astral, L"", 0);
    if (!ExpectRange(astral, 1, 0, 2)) {
        return false;
    }
    if (!ExpectRange(astral, 3, 3, 4)) {
        return false;
    }
    return true;
}

bool TestInvalid() {
    ScreenSnapshot screen = MakeScreen(1, L"a");
    sutty::app::WordRange range{777, 888};
    if (sutty::app::FindWordRange(screen, 0, 0, nullptr, &range) ||
        range.first_column != 777 || range.last_column != 888) {
        return false;
    }
    if (sutty::app::FindWordRange(screen, 0, 0, sutty::app::IsWordCell,
                                  nullptr)) {
        return false;
    }
    if (sutty::app::FindWordRange(screen, 1, 0, sutty::app::IsWordCell,
                                  &range) ||
        sutty::app::FindWordRange(screen, 0, 1, sutty::app::IsWordCell,
                                  &range)) {
        return false;
    }

    ScreenSnapshot broken;
    broken.cols = 1;
    broken.rows = 1;
    broken.lines.resize(1);
    AddCell(&broken, L"", 0);
    if (sutty::app::FindWordRange(broken, 0, 0, sutty::app::IsWordCell,
                                  &range)) {
        return false;
    }
    return true;
}

bool TestClassifier() {
    Cell cell;
    cell.cluster = L"a";
    cell.width_cells = 1;
    if (!sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"7";
    if (!sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"_";
    if (!sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"-";
    if (sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L" ";
    if (sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"中";
    if (!sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"，";
    if (sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"e\u0301";
    if (!sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"\xD83D\xDE00";
    if (sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"\xD801\xDC00";
    if (!sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"\xD835\xDC00";
    if (!sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"\xD840\xDC00";
    if (!sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"\xD835\xDFCE";
    if (!sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"\xD801";
    if (sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.cluster = L"\xD801" L"a";
    if (sutty::app::IsWordCell(cell)) {
        return false;
    }
    cell.width_cells = 0;
    cell.cluster = L"a";
    if (sutty::app::IsWordCell(cell)) {
        return false;
    }
    return true;
}

}  // namespace

int main() {
    const bool words = TestWords();
    const bool invalid = TestInvalid();
    const bool classifier = TestClassifier();
    const bool pass = words && invalid && classifier;
    std::printf("selection_text words=%d invalid=%d classifier=%d exit=%d\n",
                words ? 1 : 0, invalid ? 1 : 0, classifier ? 1 : 0,
                pass ? 0 : 1);
    return pass ? 0 : 1;
}
