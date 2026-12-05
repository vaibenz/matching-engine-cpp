#include <limits>
#include <random>
#include <set>

#include "check.hpp"
#include "me/price_bitmap.hpp"

using me::PriceBitmap;

// Compare against std::set on random sets, including the edges of words
// (63, 64) and of summary words (4095, 4096).
TEST(price_bitmap_matches_std_set) {
    constexpr std::int64_t kMax = 20'000;
    std::mt19937_64 rng(3);
    for (int round = 0; round < 30; ++round) {
        PriceBitmap bm(kMax);
        std::set<std::int64_t> ref;
        int fill = 1 + static_cast<int>(rng() % 60);
        for (int i = 0; i < fill; ++i) {
            std::int64_t p = rng() % 4 == 0 ? std::int64_t{4095 + static_cast<std::int64_t>(rng() % 3)}
                                            : static_cast<std::int64_t>(rng() % (kMax + 1));
            bm.set(p);
            ref.insert(p);
        }
        for (int i = 0; i < fill / 3; ++i) {
            auto it = std::next(ref.begin(), static_cast<long>(rng() % ref.size()));
            bm.clear(*it);
            ref.erase(it);
        }
        for (std::int64_t p : {std::int64_t{0}, std::int64_t{63}, std::int64_t{64}, std::int64_t{4095},
                               std::int64_t{4096}, kMax, static_cast<std::int64_t>(rng() % kMax)}) {
            auto up = ref.lower_bound(p);
            CHECK_EQ(bm.next_at_or_after(p), up == ref.end() ? PriceBitmap::kNone : *up);
            auto dn = ref.upper_bound(p);
            CHECK_EQ(bm.prev_at_or_before(p), dn == ref.begin() ? PriceBitmap::kNone : *std::prev(dn));
        }
    }
}

// next_at_or_after already answered kNone for a price past the last word, but
// prev_at_or_before indexed words_ with it directly: asked about any price
// above the bitmap's range it read past the end of the vector (a heap overflow
// under ASan, garbage or a crash otherwise) instead of answering with the
// highest set price, which is what "highest set price <= p" means there.
TEST(price_bitmap_searches_from_beyond_the_top) {
    PriceBitmap bm(100);
    CHECK_EQ(bm.prev_at_or_before(1'000), PriceBitmap::kNone);
    bm.set(3);
    bm.set(100);
    for (std::int64_t p : {std::int64_t{101}, std::int64_t{128}, std::int64_t{1'000}, std::int64_t{1} << 40,
                           std::numeric_limits<std::int64_t>::max()}) {
        CHECK_EQ(bm.prev_at_or_before(p), 100);
        CHECK_EQ(bm.next_at_or_after(p), PriceBitmap::kNone);
    }
    bm.clear(100);
    CHECK_EQ(bm.prev_at_or_before(std::int64_t{1} << 40), 3);
}

// The mirror case at the bottom. A negative price shifted to a negative word
// index, which as a size_t is past the end, so next_at_or_after answered kNone
// for any price below 0 even with bits set, instead of the lowest set price
// that "lowest set price >= p" asks for. It now searches from bit 0.
TEST(price_bitmap_searches_from_below_the_bottom) {
    PriceBitmap bm(100);
    CHECK_EQ(bm.next_at_or_after(-1), PriceBitmap::kNone);
    bm.set(70);
    bm.set(100);
    for (std::int64_t p : {std::int64_t{-1}, std::int64_t{-63}, std::int64_t{-64}, std::int64_t{-1} << 40,
                           std::numeric_limits<std::int64_t>::min()}) {
        CHECK_EQ(bm.next_at_or_after(p), 70);
        CHECK_EQ(bm.prev_at_or_before(p), PriceBitmap::kNone);
    }
    bm.set(0);
    CHECK_EQ(bm.next_at_or_after(-5), 0);
    bm.clear(0);
    bm.clear(70);
    CHECK_EQ(bm.next_at_or_after(std::numeric_limits<std::int64_t>::min()), 100);
}
