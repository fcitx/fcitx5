/*
 * SPDX-FileCopyrightText: 2026-2026 CSSlayer <wengxt@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 */
#ifndef _FCITX_MODULES_SPELL_RADIXTRIE_H_
#define _FCITX_MODULES_SPELL_RADIXTRIE_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include <ranges>
#include <span>
#include "fcitx-utils/endian_p.h"
#include "fcitx-utils/utf8.h"

namespace fcitx {

namespace detail {

inline constexpr uint32_t kRadixLeafFlag = 0x80000000U;
inline constexpr uint32_t kRadixMaxEntryCount =
    std::numeric_limits<uint16_t>::max();
inline constexpr uint32_t kRadixMaxLabelOffset = (1U << 24U) - 1U;
inline constexpr uint32_t kRadixMaxLabelLen =
    std::numeric_limits<uint8_t>::max();

inline bool isLeafNodeIndex(uint32_t idx) noexcept {
    return (idx & kRadixLeafFlag) != 0;
}

inline uint32_t leafEntryIndex(uint32_t idx) noexcept {
    return idx & ~kRadixLeafFlag;
}

inline uint32_t makeLeafNodeIndex(uint32_t entryIdx) noexcept {
    return kRadixLeafFlag | entryIdx;
}

struct RadixTrieHeader {
    uint32_t nodeCount;
    uint32_t edgeCount;
    uint32_t entryCount;
    uint32_t labelPoolSize;
};
static_assert(sizeof(RadixTrieHeader) == 16);

struct RadixTrieNodeData {
    uint32_t edgeStart;  // Start index in edges[]; next node's edgeStart
                         // (or edges.size() for last node) gives end index
    uint32_t entryStart; // Start index in entryValues[] / entryWeights[]
    uint16_t minWeight;
    uint16_t entryCount;
};
static_assert(sizeof(RadixTrieNodeData) == 12);

struct RadixTrieEdgeData {
    uint32_t labelOffset() const noexcept {
        return le32toh(labelOffsetAndLen_) & kRadixMaxLabelOffset;
    }
    uint8_t labelLen() const noexcept {
        return static_cast<uint8_t>(le32toh(labelOffsetAndLen_) >> 24U);
    }
    void setLabel(uint32_t offset, uint8_t len) noexcept {
        labelOffsetAndLen_ = htole32((offset & kRadixMaxLabelOffset) |
                                     (static_cast<uint32_t>(len) << 24U));
    }

    bool isLeaf() const noexcept { return isLeafNodeIndex(le32toh(child_)); }
    uint32_t childIndex() const noexcept {
        return leafEntryIndex(le32toh(child_));
    }
    uint32_t rawChild() const noexcept { return le32toh(child_); }
    void setNodeChild(uint32_t nodeIdx) noexcept { child_ = htole32(nodeIdx); }
    void setLeafChild(uint32_t entryIdx) noexcept {
        child_ = htole32(makeLeafNodeIndex(entryIdx));
    }

private:
    uint32_t labelOffsetAndLen_ = 0; // bits 0..23: offset, bits 24..31: byteLen
    uint32_t child_ = 0;             // bit 31: leaf flag; bits 0..30: idx
};
static_assert(sizeof(RadixTrieEdgeData) == 8);

template <typename T>
inline std::optional<std::span<const T>>
consumeSpan(std::span<const std::byte> &bytes, size_t count) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    static_assert(alignof(T) <= alignof(uint32_t));
    if (count > bytes.size() / sizeof(T)) {
        return std::nullopt;
    }
    const auto byteLen = count * sizeof(T);
    const auto slice = bytes.first(byteLen);
    bytes = bytes.subspan(byteLen);
    return std::span<const T>{reinterpret_cast<const T *>(slice.data()), count};
}

inline size_t utf8FirstCharByteLen(std::string_view s) noexcept {
    if (s.empty()) {
        return 0;
    }
    const auto b = static_cast<uint8_t>(s[0]);
    size_t len = 1;
    if (b < 0x80U) {
        len = 1;
    } else if ((b & 0xE0U) == 0xC0U) {
        len = 2;
    } else if ((b & 0xF0U) == 0xE0U) {
        len = 3;
    } else if ((b & 0xF8U) == 0xF0U) {
        len = 4;
    }
    return std::min(len, s.size());
}

} // namespace detail

/**
 * Zero-copy, read-only view over a serialized compact UTF-8 Radix Trie.
 *
 * Maps UTF-8 keys to (uint32_t value, uint16_t weight) entries, supporting
 * multiple entries per key and maintaining each subtree's minimum weight for
 * branch-and-bound / best-first search.
 *
 * The caller retains ownership of the backing byte buffer (e.g. MappedBuffer).
 *
 * Serialized mmap binary layout (all integer fields are little-endian):
 *
 *   +--------------------------------------------------------------+
 *   | RadixTrieHeader (16B)                                        |
 *   |   nodeCount | edgeCount | entryCount | labelPoolSize         |
 *   +--------------------------------------------------------------+
 *   | RadixTrieNodeData[nodeCount] (12B each, BFS-ordered)         |
 *   |   edgeStart(4) | entryStart(4) | minWeight(2) | entryCnt(2)  |
 *   |     edges of node i span [nodes[i].edgeStart, edgeEnd),      |
 *   |     where edgeEnd = nodes[i+1].edgeStart (or edgeCount)      |
 *   +--------------------------------------------------------------+
 *   | RadixTrieEdgeData[edgeCount] (8B each, sorted per node)      |
 *   |   labelOffsetAndLen(4) | child(4)                            |
 *   |     labelOffsetAndLen: [bits 0..23: offset][24..31: byteLen] |
 *   |     child: bit 31 = 0 -> internal node index in nodes[]      |
 *   |            bit 31 = 1 -> singleton leaf entry idx in entries |
 *   +--------------------------------------------------------------+
 *   | entryValues[entryCount]  (uint32_t, 4B each)                 |
 *   +--------------------------------------------------------------+
 *   | entryWeights[entryCount] (uint16_t, 2B each)                 |
 *   +--------------------------------------------------------------+
 *   | labelPool[labelPoolSize] (UTF-8 edge labels, deduplicated)   |
 *   +--------------------------------------------------------------+
 */
class RadixTrieView {
public:
    using NodeIndex = uint32_t;
    static constexpr NodeIndex kRoot = 0;

    class Node {
    public:
        uint16_t minWeight() const noexcept { return minWeight_; }

    private:
        friend class RadixTrieView;
        Node(uint32_t edgeStart, uint32_t entryStart, uint32_t edgeCount,
             uint16_t minWeight, uint16_t entryCount) noexcept
            : edgeStart_(edgeStart), entryStart_(entryStart),
              edgeCount_(edgeCount), minWeight_(minWeight),
              entryCount_(entryCount) {}

        uint32_t edgeStart_;
        uint32_t entryStart_;
        uint32_t edgeCount_;
        uint16_t minWeight_;
        uint16_t entryCount_;
    };

    struct Edge {
        std::string_view label;
        NodeIndex child;
    };

    struct Entry {
        uint32_t value;
        uint16_t weight;
    };

    struct PrefixMatch {
        NodeIndex node;
        std::string_view remainingLabel;
    };

    bool load(std::span<const std::byte> buffer) noexcept {
        reset();
        static_assert(alignof(detail::RadixTrieHeader) == alignof(uint32_t));
        static_assert(alignof(detail::RadixTrieNodeData) == alignof(uint32_t));
        static_assert(alignof(detail::RadixTrieEdgeData) == alignof(uint32_t));
        if (reinterpret_cast<uintptr_t>(buffer.data()) %
                alignof(detail::RadixTrieHeader) !=
            0) {
            return false;
        }
        const auto headerSpan =
            detail::consumeSpan<detail::RadixTrieHeader>(buffer, 1);
        if (!headerSpan) {
            return false;
        }
        const auto &header = (*headerSpan)[0];

        const auto nodeCount = le32toh(header.nodeCount);
        const auto edgeCount = le32toh(header.edgeCount);
        const auto entryCount = le32toh(header.entryCount);
        const auto labelPoolSize = le32toh(header.labelPoolSize);
        if (nodeCount == 0 || nodeCount >= detail::kRadixLeafFlag ||
            entryCount >= detail::kRadixLeafFlag) {
            return false;
        }

        const auto nodes =
            detail::consumeSpan<detail::RadixTrieNodeData>(buffer, nodeCount);
        const auto edges =
            detail::consumeSpan<detail::RadixTrieEdgeData>(buffer, edgeCount);
        const auto entryValues =
            detail::consumeSpan<uint32_t>(buffer, entryCount);
        const auto entryWeights =
            detail::consumeSpan<uint16_t>(buffer, entryCount);
        const auto labels = detail::consumeSpan<char>(buffer, labelPoolSize);
        if (!nodes || !edges || !entryValues || !entryWeights || !labels ||
            !buffer.empty()) {
            return false;
        }

        nodes_ = *nodes;
        edges_ = *edges;
        entryValues_ = *entryValues;
        entryWeights_ = *entryWeights;
        labelPool_ = {labels->data(), labels->size()};

        if (!validate()) {
            reset();
            return false;
        }
        return true;
    }

    bool empty() const noexcept { return nodes_.empty(); }
    size_t nodeCount() const noexcept { return nodes_.size(); }
    size_t edgeCount() const noexcept { return edges_.size(); }
    size_t entryCount() const noexcept { return entryValues_.size(); }

    Node node(NodeIndex idx) const noexcept {
        if (detail::isLeafNodeIndex(idx)) {
            const auto entryIdx = detail::leafEntryIndex(idx);
            return {0, entryIdx, 0, le16toh(entryWeights_[entryIdx]), 1};
        }
        const auto &raw = nodes_[idx];
        const auto edgeStart = le32toh(raw.edgeStart);
        const auto edgeEnd = (idx + 1 < nodes_.size())
                                 ? le32toh(nodes_[idx + 1].edgeStart)
                                 : static_cast<uint32_t>(edges_.size());
        return {edgeStart, le32toh(raw.entryStart), edgeEnd - edgeStart,
                le16toh(raw.minWeight), le16toh(raw.entryCount)};
    }

    auto edges(const Node &n) const noexcept {
        return edges_.subspan(n.edgeStart_, n.edgeCount_) |
               std::views::transform(
                   [this](const detail::RadixTrieEdgeData &raw) {
                       return toEdge(raw);
                   });
    }

    auto entries(const Node &n) const noexcept {
        return std::views::iota(
                   n.entryStart_,
                   static_cast<uint32_t>(n.entryStart_ + n.entryCount_)) |
               std::views::transform(
                   [this](uint32_t entryIdx) { return toEntry(entryIdx); });
    }

    std::optional<PrefixMatch>
    walkPrefix(std::string_view prefix) const noexcept {
        if (empty()) {
            return std::nullopt;
        }
        NodeIndex cur = kRoot;
        while (!prefix.empty()) {
            const size_t chLen = detail::utf8FirstCharByteLen(prefix);
            const auto e = findEdge(cur, prefix.substr(0, chLen));
            if (!e) {
                return std::nullopt;
            }
            if (prefix.size() <= e->label.size()) {
                if (!e->label.starts_with(prefix)) {
                    return std::nullopt;
                }
                return PrefixMatch{
                    .node = e->child,
                    .remainingLabel = e->label.substr(prefix.size()),
                };
            }
            if (!prefix.starts_with(e->label)) {
                return std::nullopt;
            }
            prefix.remove_prefix(e->label.size());
            cur = e->child;
        }
        return PrefixMatch{
            .node = cur,
            .remainingLabel = {},
        };
    }

private:
    void reset() noexcept {
        nodes_ = {};
        edges_ = {};
        entryValues_ = {};
        entryWeights_ = {};
        labelPool_ = {};
    }

    Edge toEdge(const detail::RadixTrieEdgeData &raw) const noexcept {
        return Edge{
            .label = labelPool_.substr(raw.labelOffset(), raw.labelLen()),
            .child = raw.rawChild(),
        };
    }

    Entry toEntry(uint32_t entryIdx) const noexcept {
        return Entry{
            .value = le32toh(entryValues_[entryIdx]),
            .weight = le16toh(entryWeights_[entryIdx]),
        };
    }

    std::optional<Edge> findEdge(NodeIndex idx,
                                 std::string_view firstChar) const noexcept {
        const auto n = node(idx);
        const auto nodeEdges = edges(n);
        const auto edgeFirstChar = [](const Edge &e) {
            return e.label.substr(0, detail::utf8FirstCharByteLen(e.label));
        };
        const auto it = std::ranges::lower_bound(nodeEdges, firstChar,
                                                 std::less<>{}, edgeFirstChar);
        if (it == nodeEdges.end()) {
            return std::nullopt;
        }
        const Edge e = *it;
        if (edgeFirstChar(e) != firstChar) {
            return std::nullopt;
        }
        return e;
    }

    bool validate() const noexcept {
        const bool edgesValid = std::ranges::all_of(
            edges_, [this](const detail::RadixTrieEdgeData &raw) {
                const uint8_t len = raw.labelLen();
                if (len == 0 || static_cast<uint64_t>(raw.labelOffset()) + len >
                                    labelPool_.size()) {
                    return false;
                }
                return raw.isLeaf() ? raw.childIndex() < entryValues_.size()
                                    : raw.childIndex() < nodes_.size();
            });
        if (!edgesValid || le32toh(nodes_[0].edgeStart) != 0) {
            return false;
        }
        // Nodes are serialized in BFS order, so internal children strictly
        // follow their parent (`childIndex > idx`), guaranteeing acyclicity and
        // allowing a reverse pass to verify `minWeight` lower bounds.
        for (size_t idx = nodes_.size(); idx-- > 0;) {
            const auto &rawNode = nodes_[idx];
            const auto edgeStart = le32toh(rawNode.edgeStart);
            const auto edgeEnd = (idx + 1 < nodes_.size())
                                     ? le32toh(nodes_[idx + 1].edgeStart)
                                     : static_cast<uint32_t>(edges_.size());
            const auto entryStart = le32toh(rawNode.entryStart);
            const auto entryCount = le16toh(rawNode.entryCount);
            if (edgeStart > edgeEnd ||
                static_cast<uint64_t>(entryStart) + entryCount >
                    entryValues_.size()) {
                return false;
            }
            uint16_t minSubtreeWeight = std::numeric_limits<uint16_t>::max();
            for (const auto w : entryWeights_.subspan(entryStart, entryCount)) {
                minSubtreeWeight = std::min(minSubtreeWeight, le16toh(w));
            }
            for (const auto &rawEdge :
                 edges_.subspan(edgeStart, edgeEnd - edgeStart)) {
                if (rawEdge.isLeaf()) {
                    minSubtreeWeight =
                        std::min(minSubtreeWeight,
                                 le16toh(entryWeights_[rawEdge.childIndex()]));
                } else {
                    if (rawEdge.childIndex() <= idx) {
                        return false;
                    }
                    minSubtreeWeight = std::min(
                        minSubtreeWeight,
                        le16toh(nodes_[rawEdge.childIndex()].minWeight));
                }
            }
            if (le16toh(rawNode.minWeight) > minSubtreeWeight) {
                return false;
            }
        }
        return true;
    }

    std::span<const detail::RadixTrieNodeData> nodes_;
    std::span<const detail::RadixTrieEdgeData> edges_;
    std::span<const uint32_t> entryValues_;
    std::span<const uint16_t> entryWeights_;
    std::string_view labelPool_;
};

/**
 * Offline builder that constructs a compressed, BFS-ordered UTF-8 Radix Trie
 * readable by RadixTrieView.
 */
class RadixTrieBuilder {
public:
    RadixTrieBuilder() { nodes_.emplace_back(); }

    void add(std::string_view key, uint32_t value, uint16_t weight = 0) {
        if (finalized_) {
            throw std::logic_error(
                "Cannot add to RadixTrieBuilder after serialize()");
        }
        if (!key.empty() && (key.find('\0') != std::string_view::npos ||
                             !utf8::validate(key))) {
            throw std::invalid_argument("RadixTrie key must be valid UTF-8");
        }
        uint32_t cur = 0;
        nodes_[cur].minWeight = std::min(nodes_[cur].minWeight, weight);
        size_t pos = 0;
        while (pos < key.size()) {
            const size_t chLen = detail::utf8FirstCharByteLen(key.substr(pos));
            const std::string_view ch = key.substr(pos, chLen);
            pos += chLen;

            auto &edges = nodes_[cur].edges;
            const auto iter = std::ranges::lower_bound(edges, ch, std::less<>{},
                                                       &BuildEdge::label);
            if (iter == edges.end() || iter->label != ch) {
                const auto insertOffset = iter - edges.begin();
                const auto nextIdx = static_cast<uint32_t>(nodes_.size());
                nodes_.emplace_back();
                auto &curEdges = nodes_[cur].edges;
                curEdges.emplace(curEdges.begin() + insertOffset,
                                 std::string(ch), nextIdx);
                cur = nextIdx;
            } else {
                cur = iter->child;
            }
            nodes_[cur].minWeight = std::min(nodes_[cur].minWeight, weight);
        }
        nodes_[cur].entries.push_back(BuildEntry{
            .value = value,
            .weight = weight,
        });
    }

    std::vector<std::byte> serialize() {
        if (finalized_) {
            throw std::logic_error(
                "RadixTrieBuilder::serialize() already called");
        }
        finalized_ = true;
        compressChains();

        // Sort each node's edges by UTF-8 label (matches first-char codepoint
        // order) and entries by weight ascending.
        for (auto &n : nodes_) {
            if (!n.alive) {
                continue;
            }
            std::ranges::sort(n.edges,
                              [](const BuildEdge &lhs, const BuildEdge &rhs) {
                                  return lhs.label < rhs.label;
                              });
            std::ranges::stable_sort(
                n.entries, [](const BuildEntry &lhs, const BuildEntry &rhs) {
                    return lhs.weight < rhs.weight;
                });
        }

        // BFS reorder surviving non-singleton-leaf nodes so shallow/hot nodes
        // are contiguous in memory.
        std::vector<uint32_t> internalOrder;
        std::vector<uint32_t> oldToNew(nodes_.size(), 0);
        internalOrder.push_back(0);
        for (size_t i = 0; i < internalOrder.size(); ++i) {
            const uint32_t u = internalOrder[i];
            oldToNew[u] = static_cast<uint32_t>(i);
            for (const auto &e : nodes_[u].edges) {
                if (!isSingletonLeaf(e.child)) {
                    internalOrder.push_back(e.child);
                }
            }
        }
        if (internalOrder.size() >= detail::kRadixLeafFlag) {
            throw std::length_error("RadixTrie node count overflow");
        }

        std::vector<detail::RadixTrieNodeData> outNodes;
        std::vector<detail::RadixTrieEdgeData> outEdges;
        std::vector<uint32_t> outValues;
        std::vector<uint16_t> outWeights;
        outNodes.reserve(internalOrder.size());

        std::string labelPool;
        std::unordered_map<std::string, uint32_t> labelIntern;
        const auto internLabel = [&](const std::string &label) -> uint32_t {
            if (label.empty() || label.size() > detail::kRadixMaxLabelLen) {
                throw std::length_error("RadixTrie label length overflow");
            }
            if (const auto it = labelIntern.find(label);
                it != labelIntern.end()) {
                return it->second;
            }
            const size_t offset = labelPool.size();
            if (offset > detail::kRadixMaxLabelOffset) {
                throw std::length_error("RadixTrie label pool overflow");
            }
            labelPool.append(label);
            const auto off32 = static_cast<uint32_t>(offset);
            labelIntern.emplace(label, off32);
            return off32;
        };

        const auto emitEntries = [&](uint32_t nodeIdx) -> uint32_t {
            const auto start = static_cast<uint32_t>(outValues.size());
            for (const auto &entry : nodes_[nodeIdx].entries) {
                outValues.push_back(htole32(entry.value));
                outWeights.push_back(htole16(entry.weight));
            }
            return start;
        };

        for (const uint32_t oldIdx : internalOrder) {
            const auto &n = nodes_[oldIdx];
            if (n.entries.size() > detail::kRadixMaxEntryCount) {
                throw std::length_error("RadixTrie node entry count overflow");
            }
            if (outEdges.size() >
                std::numeric_limits<uint32_t>::max() - n.edges.size()) {
                throw std::length_error("RadixTrie edge count overflow");
            }
            const auto edgeStart = static_cast<uint32_t>(outEdges.size());
            const auto entryStart = emitEntries(oldIdx);

            outNodes.push_back(detail::RadixTrieNodeData{
                .edgeStart = htole32(edgeStart),
                .entryStart = htole32(entryStart),
                .minWeight = htole16(n.minWeight),
                .entryCount = htole16(static_cast<uint16_t>(n.entries.size())),
            });

            for (const auto &e : n.edges) {
                detail::RadixTrieEdgeData edgeData{};
                edgeData.setLabel(internLabel(e.label),
                                  static_cast<uint8_t>(e.label.size()));
                if (isSingletonLeaf(e.child)) {
                    edgeData.setLeafChild(emitEntries(e.child));
                } else {
                    edgeData.setNodeChild(oldToNew[e.child]);
                }
                outEdges.push_back(edgeData);
            }
        }

        if (outValues.size() >= detail::kRadixLeafFlag) {
            throw std::length_error("RadixTrie entry count overflow");
        }

        detail::RadixTrieHeader header{};
        header.nodeCount = htole32(static_cast<uint32_t>(outNodes.size()));
        header.edgeCount = htole32(static_cast<uint32_t>(outEdges.size()));
        header.entryCount = htole32(static_cast<uint32_t>(outValues.size()));
        header.labelPoolSize = htole32(static_cast<uint32_t>(labelPool.size()));

        const size_t totalSize =
            sizeof(header) +
            (outNodes.size() * sizeof(detail::RadixTrieNodeData)) +
            (outEdges.size() * sizeof(detail::RadixTrieEdgeData)) +
            (outValues.size() * sizeof(uint32_t)) +
            (outWeights.size() * sizeof(uint16_t)) + labelPool.size();
        std::vector<std::byte> result;
        result.reserve(totalSize);
        const auto appendBytes = [&result](std::span<const std::byte> bytes) {
            result.insert(result.end(), bytes.begin(), bytes.end());
        };
        appendBytes(std::as_bytes(std::span{&header, 1}));
        appendBytes(std::as_bytes(std::span{outNodes}));
        appendBytes(std::as_bytes(std::span{outEdges}));
        appendBytes(std::as_bytes(std::span{outValues}));
        appendBytes(std::as_bytes(std::span{outWeights}));
        appendBytes(std::as_bytes(std::span{labelPool}));
        return result;
    }

private:
    struct BuildEdge {
        std::string label;
        uint32_t child;
    };
    struct BuildEntry {
        uint32_t value;
        uint16_t weight;
    };
    struct BuildNode {
        std::vector<BuildEdge> edges;
        std::vector<BuildEntry> entries;
        uint16_t minWeight = std::numeric_limits<uint16_t>::max();
        bool alive = true;
    };

    bool isSingletonLeaf(uint32_t idx) const noexcept {
        return idx != 0 && nodes_[idx].edges.empty() &&
               nodes_[idx].entries.size() == 1;
    }

    void compressChains() {
        for (auto &node : nodes_) {
            if (!node.alive) {
                continue;
            }
            for (auto &e : node.edges) {
                while (true) {
                    const uint32_t c = e.child;
                    if (!nodes_[c].alive || !nodes_[c].entries.empty() ||
                        nodes_[c].edges.size() != 1) {
                        break;
                    }
                    const auto &nextEdge = nodes_[c].edges[0];
                    if (e.label.size() + nextEdge.label.size() >
                        detail::kRadixMaxLabelLen) {
                        break;
                    }
                    e.label.append(nextEdge.label);
                    e.child = nextEdge.child;
                    nodes_[c].alive = false;
                }
            }
        }
    }

    std::vector<BuildNode> nodes_;
    bool finalized_ = false;
};

} // namespace fcitx

#endif // _FCITX_MODULES_SPELL_RADIXTRIE_H_
