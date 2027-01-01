// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <cstddef>
#include "fcitx/candidatelist.h"

namespace fcitx::classicui {
// A visible index skips placeholders. Fixed layouts already have the
// source index, either relative to the native page or in the bulk list.
struct CandidatePosition {
    size_t index = 0;
    enum { Visible, Page, Bulk } kind = Visible;
};

// Index is global for bulk lists, relative to the native page otherwise.
inline const CandidateWord *fixedCandidate(const CandidateList &list, int index,
                                           bool pageLocal = false) {
    if (index < 0)
        return nullptr;
    try {
        if (auto *bulk = list.toBulk(); bulk && !pageLocal) {
            int n = bulk->totalSize();
            if (n >= 0 && index >= n)
                return nullptr;
            return &bulk->candidateFromAll(index);
        }
        if (index < list.size())
            return &list.candidate(index);
    } catch (...) {
        // BulkCandidateList allows providers without a known total size to
        // signal the end by exception, without specifying its type.
    }
    return nullptr;
}
} // namespace fcitx::classicui
