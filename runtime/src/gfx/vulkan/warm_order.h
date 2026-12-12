// SPDX-License-Identifier: MPL-2.0
// (VR fork, 2026-12-11) Which saved pipelines are prepared at the start when the pool of ready pipelines cannot hold
// them all (pipeline_worker.cpp, "Prepare shaders at start").
//
// They were taken in first-seen order, so the places played last were left out every session (a PC with 6,963 saved
// and room for 6,149: the last 814, Dragon Roost Cavern's among them, were made again on demand at each visit). Most of
// a database is repeats: the same shaders, descriptors and fixed state saved under another guest shader's key (5,392 of
// those 6,963). A repeat left out costs little: its twin's compile put it into the driver's cache, so the demand build
// is short. Now, only when they do not all fit:
//   1. the first `head` in first-seen order, as before (the boot's, title's and file select's);
//   2. one of each distinct pipeline not among them, newest first;
//   3. the repeats, newest first, while there is room.
// Only the choice and its order change: each is still compiled, kept and handed over by its own key and exact checks.
#pragma once
#include <algorithm>
#include <cstddef>
#include <unordered_set>
#include <utility>
#include <vector>

namespace warm_order {

struct Counts { size_t distinct = 0, distinctLeftOut = 0, leftOut = 0; };

// todo: in first-seen order. content(item): equal for two items that make the same pipeline (hashable by std::hash)
template <class T, class Content>
Counts choose(std::vector<T>& todo, size_t room, size_t head, Content content) {
    Counts counts;
    if (todo.size() <= room) return counts;  // (they all fit: the order as it was)
    head = std::min(head, room);
    std::unordered_set<decltype(content(todo[0]))> seen;
    seen.reserve(todo.size());
    std::vector<T> out, repeats;
    out.reserve(todo.size());
    for (size_t i = 0; i < head; ++i) {
        seen.insert(content(todo[i]));
        out.push_back(std::move(todo[i]));
    }
    for (size_t i = todo.size(); i-- > head;)
        (seen.insert(content(todo[i])).second ? out : repeats).push_back(std::move(todo[i]));
    counts.distinct = seen.size();
    counts.distinctLeftOut = out.size() > room ? out.size() - room : 0;
    for (auto& r : repeats) out.push_back(std::move(r));
    counts.leftOut = out.size() - room;
    out.resize(room);
    todo = std::move(out);
    return counts;
}

}  // namespace warm_order
