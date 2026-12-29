/*
 * SPDX-FileCopyrightText: 2012-2012 Yichao Yu <yyc1992@gmail.com>
 * SPDX-FileCopyrightText: 2017-2017 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */

#include "spell-custom-dict.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <format>
#include <ranges>
#include <span>
#include "fcitx-utils/charutils.h"
#include "fcitx-utils/endian_p.h"
#include "fcitx-utils/fs.h"
#include "fcitx-utils/mappedbuffer.h"
#include "fcitx-utils/standardpaths.h"
#include "fcitx-utils/stringutils.h"
#include "fcitx-utils/utf8.h"
#include "radixtrie.h"
#include "spell-custom-dict-format.h"

namespace fcitx {

namespace {

// Noisy-channel scoring in negative log2 probability (bits, lower is better):
//   totalCost = freqCost + editCost + suffixCost
// Every +1.0 bit corresponds to roughly 2x lower probability/frequency.
//
// - kEditCost (9.5 bits, ~720x freq ratio): substitution/insertion/deletion
//   penalty so a 1-edit typo correction only outranks an exact prefix match
//   when the corrected word is substantially more frequent.
// - kTransposeCost (6.0 bits, ~64x freq ratio): adjacent swap (e.g. teh->the)
//   is much more common than arbitrary typos, so it carries a lower penalty.
// - kSuffixBaseCost / kSuffixCharCost: mild penalty for unentered suffix
//   characters; prefers exact matches over equally frequent completions while
//   letting common longer words (e.g. prog->program/programming) beat rare
//   short words.
constexpr float kEditCost = 9.5F;
constexpr float kShortWordEditCost = 11.0F;
constexpr float kFirstCharMismatchPenalty = 2.0F;
constexpr float kTransposeCost = 6.0F;
constexpr float kSuffixBaseCost = 1.5F;
constexpr float kSuffixCharCost = 0.35F;
// Penalty (~11x frequency ratio) added to non-exact inflected forms when
// SpellHintOption::NoInflection is requested, preferring base lemmas on prefix
// completions while still allowing 1-edit plural typos to correct to plurals.
constexpr float kInflectedPenalty = 3.5F;
constexpr float kInf = std::numeric_limits<float>::infinity();

constexpr size_t maxEditDistance(size_t wordLen) noexcept {
    if (wordLen <= 2) {
        return 0;
    }
    if (wordLen <= 5) {
        return 1;
    }
    return 2;
}

std::vector<std::string> candidateDictLangs(const std::string &lang) {
    if (lang.empty()) {
        return {};
    }
    std::vector<std::string> candidates;
    candidates.push_back(lang);
    if (const auto pos = lang.find('_'); pos != std::string::npos && pos > 0) {
        candidates.push_back(lang.substr(0, pos));
    }
    return candidates;
}

std::optional<SpellDictHeader>
parseSpellDictHeader(std::span<const std::byte> bytes) noexcept {
    static_assert(alignof(SpellDictHeader) == alignof(uint32_t));
    if (bytes.size() < sizeof(SpellDictHeader) ||
        (reinterpret_cast<uintptr_t>(bytes.data()) %
         alignof(SpellDictHeader)) != 0) {
        return std::nullopt;
    }
    const auto &header =
        *reinterpret_cast<const SpellDictHeader *>(bytes.data());
    const auto maxKeyChars = le32toh(header.maxKeyChars);
    if (std::string_view(header.magic.data(), header.magic.size()) !=
            kSpellDictBinMagic ||
        maxKeyChars > kSpellWordMaxLen) {
        return std::nullopt;
    }
    return SpellDictHeader{
        .magic = header.magic,
        .trieBytes = le32toh(header.trieBytes),
        .stringPoolBytes = le32toh(header.stringPoolBytes),
        .maxKeyChars = maxKeyChars,
    };
}

bool hasValidDictHeader(const std::string &candidate) {
    const auto fd = StandardPaths::global().open(
        StandardPathsType::PkgData,
        std::format("spell/{}_dict.fscd", candidate),
        StandardPathsMode::System);
    if (!fd.isValid()) {
        return false;
    }
    alignas(SpellDictHeader) std::array<std::byte, sizeof(SpellDictHeader)>
        buf{};
    const auto n = fs::safeRead(fd.fd(), buf.data(), buf.size());
    return n >= 0 && static_cast<size_t>(n) == buf.size() &&
           parseSpellDictHeader(buf).has_value();
}

enum class WordCase : uint8_t {
    Default,
    FirstCapital,
    AllCapital,
};

bool hasUpper(std::string_view str) {
    return std::ranges::any_of(str, charutils::isupper);
}

bool isFirstCapital(std::string_view str) {
    return !str.empty() && charutils::isupper(str[0]) &&
           std::ranges::none_of(str | std::views::drop(1), charutils::isupper);
}

bool isAllCapital(std::string_view str) {
    return hasUpper(str) && std::ranges::none_of(str, charutils::islower);
}

WordCase detectWordCase(std::string_view str) {
    if (isFirstCapital(str)) {
        return WordCase::FirstCapital;
    }
    if (isAllCapital(str)) {
        return WordCase::AllCapital;
    }
    return WordCase::Default;
}

void formatWordCase(std::string &word, WordCase wordCase) {
    switch (wordCase) {
    case WordCase::AllCapital:
        for (char &c : word) {
            c = charutils::toupper(c);
        }
        break;
    case WordCase::FirstCapital:
        if (!word.empty() && !hasUpper(word)) {
            word[0] = charutils::toupper(word[0]);
        }
        break;
    case WordCase::Default:
        break;
    }
}

class TopKCollector {
public:
    TopKCollector(const RadixTrieView &trie, std::string_view stringPool,
                  size_t limit, bool matchUnfolded, WordCase wordCase,
                  SpellHintOptions options)
        : trie_(trie), stringPool_(stringPool), limit_(limit),
          matchUnfolded_(matchUnfolded), wordCase_(wordCase),
          options_(options) {
        tops_.reserve(limit + 1);
    }

    float cutoff() const noexcept {
        return (tops_.size() >= limit_) ? tops_.front().second : kInf;
    }

    template <typename KeyProvider>
    void emitNodeEntries(const RadixTrieView::Node &node, float matchCost,
                         bool exactFullMatch, const KeyProvider &getKey) {
        for (const auto &entry : trie_.entries(node)) {
            const auto ref = unpackSpellWordRef(entry.value);
            if (matchUnfolded_) {
                if (ref.flags.test(SpellWordFlag::Normalized)) {
                    continue;
                }
            } else {
                if (ref.flags.test(SpellWordFlag::Unfolded)) {
                    continue;
                }
            }
            float effectiveFreq = decodeFreqCost(entry.weight);
            if (exactFullMatch) {
                if (ref.flags.test(SpellWordFlag::Normalized)) {
                    // Apply normalization bonus at exact lookup so prefix/typo
                    // completions keep the true unclamped word frequency.
                    effectiveFreq -= kSpellNormalizedExactBonus;
                }
            } else if (options_.test(SpellHintOption::NoInflection) &&
                       ref.flags.test(SpellWordFlag::Inflected)) {
                effectiveFreq += kInflectedPenalty;
            }
            const float score = effectiveFreq + matchCost;
            if (score >= cutoff()) {
                continue;
            }
            if (ref.len == 0) {
                push(getKey(), score);
            } else if (static_cast<size_t>(ref.offset) + ref.len <=
                       stringPool_.size()) {
                const auto text = stringPool_.substr(ref.offset, ref.len);
                if (!utf8::isContinuationByte(text.front()) &&
                    text.find('\0') == std::string_view::npos &&
                    utf8::validate(text)) {
                    push(text, score);
                }
            }
        }
    }

    std::vector<std::string> sortedWords() {
        std::ranges::sort(tops_, compare);
        std::vector<std::string> result;
        result.reserve(tops_.size());
        for (auto &item : tops_) {
            result.push_back(std::move(item.first));
        }
        return result;
    }

private:
    static bool compare(const std::pair<std::string, float> &lhs,
                        const std::pair<std::string, float> &rhs) {
        return lhs.second < rhs.second;
    }

    void push(std::string_view text, float score) {
        std::string_view normalized = text;
        if (wordCase_ != WordCase::Default) {
            caseScratch_.assign(text);
            formatWordCase(caseScratch_, wordCase_);
            normalized = caseScratch_;
        }
        for (auto &existing : tops_) {
            if (existing.first == normalized) {
                if (score < existing.second) {
                    existing.second = score;
                    std::ranges::make_heap(tops_, compare);
                }
                return;
            }
        }
        tops_.emplace_back(std::string(normalized), score);
        std::ranges::push_heap(tops_, compare);
        if (tops_.size() > limit_) {
            std::ranges::pop_heap(tops_, compare);
            tops_.pop_back();
        }
    }

    const RadixTrieView &trie_;
    std::string_view stringPool_;
    size_t limit_;
    bool matchUnfolded_;
    WordCase wordCase_;
    SpellHintOptions options_;
    std::string caseScratch_;
    std::vector<std::pair<std::string, float>> tops_;
};

struct SuffixTrailNode {
    uint32_t parent;
    std::string_view label;
};

struct SuffixQueueItem {
    RadixTrieView::NodeIndex nodeIdx;
    uint32_t trailIdx;
    size_t depth;
    float lowerBound;

    bool operator>(const SuffixQueueItem &other) const noexcept {
        return lowerBound > other.lowerBound;
    }
};

size_t validatedLabelLength(std::string_view label) {
    if (label.empty()) {
        return 0;
    }
    if (label.find('\0') != std::string_view::npos) {
        return utf8::INVALID_LENGTH;
    }
    return utf8::lengthValidated(label);
}

// Best-first completion of all descendants of `startNode` (at depth
// `startDepth`, with exact Trie key `startKey`) whose match cost at depth
// D > baseDepth is `prefixBase + kSuffixBaseCost + kSuffixCharCost * D`.
void completeSuffixBestFirst(const RadixTrieView &trie,
                             RadixTrieView::NodeIndex startNode,
                             size_t startDepth, std::string_view startKey,
                             size_t maxKeyChars, float prefixBase,
                             bool emitStartNode, float startMatchCost,
                             bool startExactFullMatch,
                             TopKCollector &collector) {
    const auto rootNode = trie.node(startNode);
    if (emitStartNode && !trie.entries(rootNode).empty()) {
        collector.emitNodeEntries(rootNode, startMatchCost, startExactFullMatch,
                                  [startKey]() noexcept { return startKey; });
    }
    if (trie.edges(rootNode).empty() || startDepth >= maxKeyChars) {
        return;
    }

    constexpr uint32_t kRootTrail = std::numeric_limits<uint32_t>::max();
    std::vector<SuffixTrailNode> trail;
    trail.push_back({.parent = kRootTrail, .label = startKey});

    std::priority_queue<SuffixQueueItem, std::vector<SuffixQueueItem>,
                        std::greater<>>
        pq;
    const auto pushChildren = [&](const RadixTrieView::Node &u, size_t uDepth,
                                  uint32_t uTrailIdx) {
        for (const auto &edge : trie.edges(u)) {
            const auto child = trie.node(edge.child);
            const float childFreq = decodeFreqCost(child.minWeight());
            const float minChildCost =
                prefixBase + kSuffixBaseCost +
                (kSuffixCharCost * static_cast<float>(uDepth + 1));
            if (childFreq + minChildCost >= collector.cutoff()) {
                continue;
            }
            const size_t labelChars = validatedLabelLength(edge.label);
            if (labelChars == utf8::INVALID_LENGTH) {
                continue;
            }
            const size_t childDepth = uDepth + labelChars;
            if (childDepth > maxKeyChars) {
                continue;
            }
            const float childMatchCost =
                prefixBase + kSuffixBaseCost +
                (kSuffixCharCost * static_cast<float>(childDepth));
            const float lb = childFreq + childMatchCost;
            if (lb < collector.cutoff()) {
                const auto childTrail = static_cast<uint32_t>(trail.size());
                trail.push_back({.parent = uTrailIdx, .label = edge.label});
                pq.push(SuffixQueueItem{
                    .nodeIdx = edge.child,
                    .trailIdx = childTrail,
                    .depth = childDepth,
                    .lowerBound = lb,
                });
            }
        }
    };

    pushChildren(rootNode, startDepth, 0);
    std::string keyBuf;
    std::vector<std::string_view> segs;
    while (!pq.empty()) {
        const auto cur = pq.top();
        pq.pop();
        if (cur.lowerBound >= collector.cutoff()) {
            break;
        }
        const auto u = trie.node(cur.nodeIdx);
        const float matchCost =
            prefixBase + kSuffixBaseCost +
            (kSuffixCharCost * static_cast<float>(cur.depth));
        if (!trie.entries(u).empty()) {
            bool keyBuilt = false;
            const auto getKey = [&]() -> std::string_view {
                if (!keyBuilt) {
                    segs.clear();
                    for (uint32_t idx = cur.trailIdx; idx != kRootTrail;
                         idx = trail[idx].parent) {
                        segs.push_back(trail[idx].label);
                    }
                    keyBuf.clear();
                    for (const auto &seg : segs | std::views::reverse) {
                        keyBuf.append(seg);
                    }
                    keyBuilt = true;
                }
                return keyBuf;
            };
            collector.emitNodeEntries(u, matchCost, false, getKey);
        }
        if (!trie.edges(u).empty()) {
            pushChildren(u, cur.depth, cur.trailIdx);
        }
    }
}

void searchExact(const RadixTrieView &trie, std::string_view lowerKey,
                 TopKCollector &collector) {
    const auto match = trie.walkPrefix(lowerKey);
    if (!match || !match->remainingLabel.empty()) {
        return;
    }
    const auto node = trie.node(match->node);
    if (!trie.entries(node).empty()) {
        collector.emitNodeEntries(node, 0.0F, /*exactFullMatch=*/true,
                                  [lowerKey]() noexcept { return lowerKey; });
    }
}

void searchExactPrefix(const RadixTrieView &trie, std::string_view lowerKey,
                       size_t keyCharLen, size_t maxKeyChars,
                       TopKCollector &collector) {
    const auto match = trie.walkPrefix(lowerKey);
    if (!match) {
        return;
    }
    const size_t remChars = validatedLabelLength(match->remainingLabel);
    if (remChars == utf8::INVALID_LENGTH) {
        return;
    }
    const size_t startDepth = keyCharLen + remChars;
    std::string startKey;
    startKey.reserve(lowerKey.size() + match->remainingLabel.size());
    startKey.append(lowerKey);
    startKey.append(match->remainingLabel);
    const float prefixBase = -kSuffixCharCost * static_cast<float>(keyCharLen);
    const float startMatchCost =
        (remChars == 0) ? 0.0F
                        : (kSuffixBaseCost +
                           (kSuffixCharCost * static_cast<float>(remChars)));
    completeSuffixBestFirst(trie, match->node, startDepth, startKey,
                            maxKeyChars, prefixBase, /*emitStartNode=*/true,
                            startMatchCost,
                            /*startExactFullMatch=*/remChars == 0, collector);
}

// Column-wise bounded Optimal String Alignment (Damerau-Levenshtein) DFS over
// the compressed Radix Trie with frequency lower-bound pruning.
class FuzzyTrieSearcher {
public:
    FuzzyTrieSearcher(const RadixTrieView &trie,
                      const std::vector<uint32_t> &wordChars, size_t maxEdit,
                      size_t maxKeyChars, bool allowPrefix,
                      TopKCollector &collector)
        : trie_(trie), wordChars_(wordChars), m_(wordChars.size()),
          maxKeyChars_(maxKeyChars), allowPrefix_(allowPrefix),
          editCost_((wordChars.size() <= 4) ? kShortWordEditCost : kEditCost),
          maxEditCost_(static_cast<float>(maxEdit) * editCost_),
          maxDpDepth_(std::min(wordChars.size() + maxEdit, maxKeyChars)),
          collector_(collector), colStride_(wordChars.size() + 1),
          cols_((maxDpDepth_ + 1) * colStride_, kInf),
          path_(maxDpDepth_ + 1, 0) {
        for (size_t i = 0; i <= m_; ++i) {
            cols_[i] = static_cast<float>(i) * editCost_;
        }
    }

    void run() {
        try {
            dfs(RadixTrieView::kRoot, 0, kInf, kInf, 0.0F);
        } catch (const std::exception &) {
            return;
        }
    }

private:
    class KeyPathGuard {
    public:
        KeyPathGuard(std::string &path, std::string_view seg)
            : path_(path), savedLen_(path.size()) {
            path_.append(seg);
        }
        ~KeyPathGuard() { path_.resize(savedLen_); }

    private:
        std::string &path_;
        size_t savedLen_;
    };

    std::span<float> colAt(size_t depth) noexcept {
        return std::span{cols_}.subspan(depth * colStride_, colStride_);
    }

    // Only expand suffix completions from an already-edited prefix when both
    // the query and matched prefix are long enough; prevents short inputs (e.g.
    // "jan" -> "an" + "d") from masquerading as 1-edit + suffix matches.
    bool canCompleteFromPrefix(float prefixEditCost,
                               size_t prefixDepth) const noexcept {
        return allowPrefix_ &&
               (prefixEditCost == 0.0F || (m_ >= 5 && prefixDepth >= 4));
    }

    // Penalize edits that alter the leading character (unless the first two
    // characters were transposed), since leading-character typos are much less
    // common than medial/trailing ones.
    float effectiveExactEditCost(float rawEditCost,
                                 size_t depth) const noexcept {
        if (rawEditCost == 0.0F || depth == 0 || m_ == 0 ||
            path_[0] == wordChars_[0]) {
            return rawEditCost;
        }
        if (depth >= 2 && m_ >= 2 && path_[0] == wordChars_[1] &&
            path_[1] == wordChars_[0]) {
            return rawEditCost;
        }
        return rawEditCost + kFirstCharMismatchPenalty;
    }

    void dfs(RadixTrieView::NodeIndex uIdx, size_t d0, float bestPrefixBase,
             float minColPrev0, float minColCurr0) {
        const auto u = trie_.node(uIdx);
        const float currentCutoff = collector_.cutoff();
        const float effMaxEditCost = std::min(maxEditCost_, currentCutoff);

        for (const auto &edge : trie_.edges(u)) {
            visitEdge(edge, d0, bestPrefixBase, minColPrev0, minColCurr0,
                      effMaxEditCost);
        }
    }

    // Advance the column-wise OSA DP from `edge`'s parent (at depth `d0`) to
    // `edge.child` by stepping through each UTF-8 codepoint in `edge.label`,
    // comparing the full query `wordChars_[0..m_-1]` against the active trie
    // path `path_[0..curDepth-1]`.
    void visitEdge(const RadixTrieView::Edge &edge, size_t d0,
                   float bestPrefixBase, float minColPrev0, float minColCurr0,
                   float effMaxEditCost) {
        const auto child = trie_.node(edge.child);
        if (decodeFreqCost(child.minWeight()) >= collector_.cutoff()) {
            return;
        }
        const KeyPathGuard keyGuard(keyPath_, edge.label);

        float curBestPrefixBase = bestPrefixBase;
        float colMinPrev = minColPrev0;
        float colMinCurr = minColCurr0;
        // Exact DP edit cost (`curr[m_]`) for the most recently processed
        // character; folded into `curBestPrefixBase` if more characters follow.
        float pendingExact = kInf;
        size_t curDepth = d0;
        bool reachedDpLimit = false;

        for (const uint32_t edgeChar : utf8::MakeUTF8CharRange(edge.label)) {
            if (edgeChar == 0) {
                return;
            }
            if (pendingExact < kInf) {
                // The previous character matched the full query within budget
                // and is not the end of `edge.label`, so any remaining letters
                // count as suffix completion from that prefix when eligible.
                if (canCompleteFromPrefix(pendingExact, curDepth)) {
                    curBestPrefixBase =
                        std::min(curBestPrefixBase,
                                 pendingExact - (kSuffixCharCost *
                                                 static_cast<float>(curDepth)));
                }
                pendingExact = kInf;
            }

            const size_t nextDepth = curDepth + 1;
            if (nextDepth > maxDpDepth_) {
                // Query-length + maxEdit depth reached: no full-word DP match
                // is possible deeper, so only continue if an ancestor matched
                // as a prefix for suffix completion.
                if (curBestPrefixBase == kInf) {
                    return;
                }
                reachedDpLimit = true;
                break;
            }

            // DP columns for trie depths (curDepth - 1, curDepth, nextDepth).
            // `curr[i]` is the minimum OSA edit cost between query prefix
            // `wordChars_[0..i-1]` and trie prefix `path_[0..nextDepth-1]`.
            const auto prev1 = colAt(curDepth);
            const auto prev2 =
                (curDepth >= 1) ? colAt(curDepth - 1) : std::span<float>{};
            const auto curr = colAt(nextDepth);
            const uint32_t prevEdgeChar =
                (curDepth >= 1) ? path_[curDepth - 1] : 0;

            path_[curDepth] = edgeChar;
            curr[0] = static_cast<float>(nextDepth) * editCost_;
            float minCol = curr[0];
            for (size_t i = 1; i <= m_; ++i) {
                const uint32_t queryChar = wordChars_[i - 1];
                const bool eq = (queryChar == edgeChar);
                const float sub = eq ? 0.0F : editCost_;
                // Match / substitute: compare `queryChar` vs `edgeChar`.
                float v = prev1[i - 1] + sub;
                // Delete `queryChar` from query / insert `edgeChar` into query.
                v = std::min(v, curr[i - 1] + editCost_);
                v = std::min(v, prev1[i] + editCost_);
                // Adjacent transposition: swap the last two query chars with
                // the last two trie path chars (`prevEdgeChar`, `edgeChar`).
                if (!eq && i >= 2 && curDepth >= 1 &&
                    queryChar == prevEdgeChar &&
                    wordChars_[i - 2] == edgeChar) {
                    v = std::min(v, prev2[i - 2] + kTransposeCost);
                }
                curr[i] = v;
                minCol = std::min(minCol, v);
            }

            if (curr[m_] <= effMaxEditCost) {
                const float effCost =
                    effectiveExactEditCost(curr[m_], nextDepth);
                pendingExact = (effCost < collector_.cutoff()) ? effCost : kInf;
            } else {
                pendingExact = kInf;
            }
            colMinPrev = colMinCurr;
            colMinCurr = minCol;
            curDepth = nextDepth;

            // Prune immediately when no prefix match exists and even the best
            // current/transposition lower bound exceeds the edit budget.
            if (curBestPrefixBase == kInf &&
                std::min(colMinCurr, colMinPrev + kTransposeCost) >
                    effMaxEditCost) {
                return;
            }
        }

        const float lastExactEditCost = reachedDpLimit ? kInf : pendingExact;
        size_t endDepth = curDepth;
        if (reachedDpLimit) {
            const size_t labelChars = validatedLabelLength(edge.label);
            if (labelChars == utf8::INVALID_LENGTH) {
                return;
            }
            endDepth = d0 + labelChars;
        }

        // Compare full-word edit cost at `edge.child` against completing from
        // the best ancestor/mid-edge prefix match.
        const float prefixMatchCost =
            (curBestPrefixBase < kInf)
                ? (curBestPrefixBase + kSuffixBaseCost +
                   (kSuffixCharCost * static_cast<float>(endDepth)))
                : kInf;
        const float wordMatchCost =
            std::min(lastExactEditCost, prefixMatchCost);

        if (!trie_.entries(child).empty() && wordMatchCost < kInf) {
            collector_.emitNodeEntries(
                child, wordMatchCost, lastExactEditCost == 0.0F,
                [this]() noexcept -> std::string_view { return keyPath_; });
        }

        if (trie_.edges(child).empty()) {
            return;
        }

        if (lastExactEditCost < kInf &&
            canCompleteFromPrefix(lastExactEditCost, endDepth)) {
            curBestPrefixBase =
                std::min(curBestPrefixBase,
                         lastExactEditCost -
                             (kSuffixCharCost * static_cast<float>(endDepth)));
        }

        const float suffixNextCost =
            (curBestPrefixBase < kInf)
                ? (curBestPrefixBase + kSuffixBaseCost +
                   (kSuffixCharCost * static_cast<float>(endDepth + 1)))
                : kInf;
        const float minChildFreq = decodeFreqCost(child.minWeight());

        // Continue DP into child subtree while within edit/depth bounds; once
        // DP bounds are exhausted, switch to best-first suffix completion.
        const float nextMinEditLb =
            std::min(colMinCurr, colMinPrev + kTransposeCost);
        if (!reachedDpLimit && endDepth < maxDpDepth_ &&
            nextMinEditLb <= effMaxEditCost) {
            const float descendantLb =
                minChildFreq + std::min(nextMinEditLb, suffixNextCost);
            if (descendantLb < collector_.cutoff()) {
                dfs(edge.child, endDepth, curBestPrefixBase, colMinPrev,
                    colMinCurr);
            }
        } else if (curBestPrefixBase < kInf &&
                   minChildFreq + suffixNextCost < collector_.cutoff()) {
            completeSuffixBestFirst(trie_, edge.child, endDepth, keyPath_,
                                    maxKeyChars_, curBestPrefixBase,
                                    /*emitStartNode=*/false, 0.0F, false,
                                    collector_);
        }
    }

    const RadixTrieView &trie_;
    const std::vector<uint32_t> &wordChars_;
    size_t m_;
    size_t maxKeyChars_;
    bool allowPrefix_;
    float editCost_;
    float maxEditCost_;
    size_t maxDpDepth_;
    TopKCollector &collector_;
    size_t colStride_;
    std::vector<float> cols_;
    std::vector<uint32_t> path_;
    std::string keyPath_;
};

} // namespace

SpellCustomDict::SpellCustomDict(const std::string &lang) { loadDict(lang); }

void SpellCustomDict::loadDict(const std::string &lang) {
    const auto fd = StandardPaths::global().open(
        StandardPathsType::PkgData, std::format("spell/{}_dict.fscd", lang),
        StandardPathsMode::System);

    if (!fd.isValid()) {
        throw std::runtime_error("failed to open dict file");
    }

    data_ = MappedBuffer(fd);
    const auto span = data_.span();
    if (const auto header = parseSpellDictHeader(span)) {
        const auto rem = span.subspan(sizeof(SpellDictHeader));
        if (header->trieBytes <= rem.size() &&
            rem.size() - header->trieBytes == header->stringPoolBytes &&
            trie_.load(rem.first(header->trieBytes))) {
            const auto poolSpan = rem.subspan(header->trieBytes);
            stringPool_ = std::string_view(
                reinterpret_cast<const char *>(poolSpan.data()),
                poolSpan.size());
            maxKeyChars_ = header->maxKeyChars;
            return;
        }
    }

    data_.reset();
    trie_ = {};
    stringPool_ = {};
    maxKeyChars_ = 0;
    throw std::runtime_error("failed to read dict file");
}

std::unique_ptr<SpellCustomDict>
SpellCustomDict::requestDict(const std::string &lang) {
    for (const auto &candidate : candidateDictLangs(lang)) {
        try {
            return std::make_unique<SpellCustomDict>(candidate);
        } catch (const std::exception &) {
            continue;
        }
    }
    return nullptr;
}

bool SpellCustomDict::checkDict(const std::string &lang) {
    return std::ranges::any_of(candidateDictLangs(lang), hasValidDictHeader);
}

std::vector<std::pair<std::string, std::string>>
SpellCustomDict::hint(const std::string &str, size_t limit,
                      SpellHintOptions options) const {
    if (limit == 0 || trie_.empty()) {
        return {};
    }
    const std::string_view fullWord(str);
    std::string_view realWord = fullWord;
    if (!delim_.empty()) {
        if (const auto pos = fullWord.find_last_of(delim_);
            pos != std::string_view::npos) {
            realWord = fullWord.substr(pos + 1);
        }
    }
    if (realWord.empty()) {
        return {};
    }

    const std::string_view prefix =
        fullWord.substr(0, fullWord.size() - realWord.size());
    const auto wordCase = detectWordCase(realWord);

    std::vector<uint32_t> wordChars;
    const std::string lowerKey = foldLowerUtf8(realWord, &wordChars);
    if (wordChars.empty()) {
        return {};
    }

    const size_t m = wordChars.size();
    const bool allowPrefix = !options.test(SpellHintOption::NoPrefix);
    const bool allowFuzzy = !options.test(SpellHintOption::NoFuzzy);
    const size_t maxEdit = allowFuzzy ? maxEditDistance(m) : 0;
    if (m > maxKeyChars_ + maxEdit) {
        return {};
    }
    const bool matchUnfolded = hasSpellFoldableChar(realWord);

    TopKCollector collector(trie_, stringPool_, limit, matchUnfolded, wordCase,
                            options);
    if (allowPrefix) {
        searchExactPrefix(trie_, lowerKey, m, maxKeyChars_, collector);
    } else {
        searchExact(trie_, lowerKey, collector);
    }
    if (maxEdit > 0) {
        FuzzyTrieSearcher searcher(trie_, wordChars, maxEdit, maxKeyChars_,
                                   allowPrefix, collector);
        searcher.run();
    }

    const auto result = collector.sortedWords();

    std::vector<std::pair<std::string, std::string>> finalResult;
    finalResult.reserve(result.size());
    for (const auto &item : result) {
        finalResult.emplace_back(item, stringutils::concat(prefix, item));
    }
    return finalResult;
}

} // namespace fcitx
