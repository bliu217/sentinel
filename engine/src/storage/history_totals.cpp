#include "storage/history_totals.h"

#include <windows.h>

namespace sentinel::storage {

int compareOrdinalIgnoringCase(std::wstring_view left, std::wstring_view right) {
    if (left.empty() || right.empty()) return static_cast<int>(!left.empty()) - static_cast<int>(!right.empty());
    // CSTR_LESS_THAN, CSTR_EQUAL, and CSTR_GREATER_THAN are 1, 2, and 3.
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
        right.data(), static_cast<int>(right.size()), TRUE) - CSTR_EQUAL;
}

}  // namespace sentinel::storage
