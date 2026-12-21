// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <stdexcept>
#include "fcitx/candidatelist.h"

namespace fcitx::classicui {
// Index is global for bulk lists, relative to the native page otherwise.
inline const CandidateWord *fixedCandidate(const CandidateList &list,
                                           int index) {
    if (index < 0)
        return nullptr;
    try {
        if (auto *bulk = list.toBulk()) {
            int n = bulk->totalSize();
            if (n >= 0 && index >= n)
                return nullptr;
            return &bulk->candidateFromAll(index);
        }
        if (index < list.size())
            return &list.candidate(index);
    } catch (const std::invalid_argument &) {
    } catch (const std::out_of_range &) {
    }
    return nullptr;
}
} // namespace fcitx::classicui
