#pragma once
#include "ir.hpp"
#include <algorithm>
#include <cstddef>
#include <iterator>
#include <map>
#include <stdexcept>

namespace mx {

// A change point governs every byte up to, but excluding, the next point.
// Nonempty memories start with one zero run. No sentinel is needed at size(),
// including at UINT64_MAX. Adjacent equal runs always coalesce.
class SparseMemory {
    using Byte = std::uint8_t;
    using Runs = std::map<U, Byte>;
    using Cursor = Runs::const_iterator;
    U bytes_;
    std::size_t limit_;
    Runs runs_;

    Cursor locate(U offset) const { return std::prev(runs_.upper_bound(offset)); }
    U end_of(Cursor it) const {
        auto after = std::next(it);
        return after == runs_.end() ? bytes_ : after->first;
    }
    bool valid(U offset, U n) const { return offset <= bytes_ && n <= bytes_ - offset; }
    static bool pay(U& fuel) {
        if (!fuel) return false;
        --fuel;
        return true;
    }
    // patch starts at dst and describes [dst,dst+n). Capture both seams
    // before erasing anything. Check work and capacity before committing.
    U replace(U dst, U n, Runs& patch, U& fuel) {
        const U end = dst + n;
        const auto first = runs_.lower_bound(dst);
        const auto last = runs_.upper_bound(end);
        const Byte tail = patch.rbegin()->second;
        if (dst && std::prev(first)->second == patch.begin()->second)
            patch.erase(patch.begin());
        if (end < bytes_) {
            const Byte following = std::prev(last)->second;
            if (following != tail) patch.emplace(end, following);
        }
        std::size_t kept = runs_.size();
        for (auto i = first; i != last; ++i) {
            if (!pay(fuel)) return 3;
            --kept;
        }
        if (patch.size() > limit_ - kept) return 4;
        if (patch.size() > fuel) return 3;
        fuel -= patch.size();
        runs_.erase(first, last);
        runs_.merge(patch); // C++17 moves already allocated nodes.
        return 0;
    }

public:
    explicit SparseMemory(U bytes, std::size_t max_runs = 65536)
        : bytes_(bytes), limit_(max_runs) {
        if (bytes && !limit_) throw std::invalid_argument("MX: no space for initial run");
        if (bytes) runs_.emplace(0, 0);
    }
    U size() const { return bytes_; }
    std::size_t runs() const { return runs_.size(); }
    Byte at(U pos) const {
        if (pos >= bytes_) throw std::out_of_range("MX: sparse byte out of range");
        return locate(pos)->second;
    }
    Byte operator[](U pos) const { return at(pos); }

    // Plan a complete little-endian store. Never commit just its first bytes.
    U store(U pos, unsigned width, U value, U& fuel) {
        if (!width || width > 8 || !valid(pos, width)) return 1;
        Runs patch;
        for (unsigned i = 0; i < width; ++i) {
            const Byte b = Byte(value >> (i * 8));
            if (patch.empty() || patch.rbegin()->second != b) patch.emplace(pos+i,b);
        }
        return replace(pos, width, patch, fuel);
    }

    U fill(U dst, U n, Byte b, U& fuel) {
        if (!valid(dst,n)) return 1;
        if (!n) return 0;
        Runs patch{{dst,b}};
        return replace(dst,n,patch,fuel);
    }
    U copy(U dst, U src, U n, U& fuel) {
        if (!valid(dst,n) || !valid(src,n)) return 1;
        if (!n || dst == src) return 0;
        // Snapshot source runs only, so either overlap direction is safe.
        Runs patch;
        auto it = locate(src);
        U offset = 0;
        while (offset < n) {
            if (!pay(fuel)) return 3;
            patch.emplace_hint(patch.end(), dst+offset, it->second);
            offset = end_of(it) - src;
            ++it;
        }
        return replace(dst,n,patch,fuel);
    }

    U find(U pos, U n, Byte value, U& fuel, U& result) const {
        if (!valid(pos,n)) return 1;
        U offset = 0;
        if (n) {
            auto it = locate(pos);
            while (offset < n) {
                if (!pay(fuel)) return 3;
                if (it->second == value) break;
                offset = end_of(it) - pos;
                ++it;
            }
        }
        result = std::min(offset,n);
        return 0;
    }
    U dot(U a, U b, U n, U& fuel, U& result) const {
        if (!valid(a,n) || !valid(b,n)) return 1;
        U sum = 0;
        if (n) {
            auto left = locate(a), right = locate(b);
            const auto sign = [](int x){ return x < 128 ? x : x - 256; };
            for (U offset = 0; offset < n;) {
                if (!pay(fuel)) return 3;
                const U x = end_of(left)-a, y = end_of(right)-b;
                const U next = std::min({n,x,y});
                sum += (next-offset) * U(sign(left->second) * sign(right->second));
                if (x == next) ++left;
                if (y == next) ++right;
                offset = next;
            }
        }
        result = sum;
        return 0;
    }
};
} // namespace mx
