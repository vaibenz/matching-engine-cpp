// RefIndex, the paged direct map from ITCH order reference to slab index,
// and LevelSide, the sorted price levels of one side of a stock (below).
// The book builder tests only feed RefIndex the sequential references a synthetic
// session hands out, so these cover what a real day also does: references
// spread over many pages, pages emptied and freed while others stay, and a
// reference coming back to a page that was freed.
#include <functional>
#include <map>
#include <random>
#include <unordered_map>

#include "check.hpp"
#include "me/itch/book_builder.hpp"

using me::itch::kNone;
using me::itch::RefIndex;

TEST(ref_index_frees_a_page_with_its_last_order_and_reuses_it) {
    RefIndex ix;
    const std::uint64_t page = RefIndex::kPage;
    CHECK_EQ(ix.find(5), kNone);  // nothing allocated yet
    CHECK_EQ(ix.find(10 * page), kNone);

    ix.insert(1, 11);
    ix.insert(2, 12);
    ix.insert(3 * page + 7, 37);  // a page of its own, with the pages between never allocated
    CHECK_EQ(ix.pages(), 2u);
    CHECK_EQ(ix.size(), 3u);
    CHECK_EQ(ix.find(2), 12u);
    CHECK_EQ(ix.find(3 * page + 7), 37u);
    CHECK_EQ(ix.find(2 * page + 7), kNone);  // inside the page table, but a page that was never made
    CHECK_EQ(ix.find(3 * page + 8), kNone);  // an empty slot in a live page

    ix.erase(1);
    CHECK_EQ(ix.pages(), 2u);  // order 2 still lives in page 0
    CHECK_EQ(ix.find(2), 12u);
    ix.erase(2);
    CHECK_EQ(ix.pages(), 1u);  // page 0 is gone with its last order
    CHECK_EQ(ix.find(1), kNone);
    CHECK_EQ(ix.find(2), kNone);
    CHECK_EQ(ix.find(3 * page + 7), 37u);

    ix.insert(2, 99);  // back into the freed page: a fresh one, every other slot empty
    CHECK_EQ(ix.pages(), 2u);
    CHECK_EQ(ix.find(2), 99u);
    CHECK_EQ(ix.find(1), kNone);
    CHECK_EQ(ix.size(), 2u);
}

// Random inserts and erases across a handful of pages against std::unordered_map,
// with every page emptied and refilled many times over. Page counts are checked
// too: a page kept after its last order leaks 256 KiB, and one freed too early
// loses live orders.
TEST(ref_index_matches_unordered_map) {
    std::mt19937_64 rng(11);
    RefIndex ix;
    std::unordered_map<std::uint64_t, std::uint32_t> ref;
    std::unordered_map<std::uint64_t, int> per_page;
    const std::uint64_t pages = 6;
    for (int i = 0; i < 300'000; ++i) {
        // Only eight references per page, so pages empty out and come back all the time.
        const std::uint64_t k = (rng() % pages) * RefIndex::kPage + rng() % 8;
        auto it = ref.find(k);
        if (it != ref.end()) {
            ix.erase(k);
            ref.erase(it);
            --per_page[k >> RefIndex::kBits];
        } else {
            const auto v = static_cast<std::uint32_t>(rng() % 1'000'000);
            ix.insert(k, v);
            ref[k] = v;
            ++per_page[k >> RefIndex::kBits];
        }
        if (i % 997 == 0) {
            for (auto [key, val] : ref) CHECK_EQ(ix.find(key), val);
            std::size_t live_pages = 0;
            for (auto [pg, n] : per_page) live_pages += n > 0;
            CHECK_EQ(ix.size(), ref.size());
            CHECK_EQ(ix.pages(), live_pages);
        }
    }
}

// LevelSide, one side of a stock's price levels kept sorted with the best at the
// back. A lookup scans the top eight levels and only then binary searches, so
// both paths and the hand over between them are run here: prices are drawn from
// a wide range around a moving touch, against std::map in the side's order.
namespace {

template <class Cmp>
void check_level_side_against_map(bool bid, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    me::itch::LevelSide side(bid);
    std::map<std::uint32_t, std::uint64_t, Cmp> ref;  // begin() is the best price
    for (int i = 0; i < 100'000; ++i) {
        // Mostly near the touch, sometimes far down the book, so the scan and the
        // binary search both find and both insert.
        const std::uint32_t price = rng() % 4 ? 1000 + static_cast<std::uint32_t>(rng() % 12)
                                              : 900 + static_cast<std::uint32_t>(rng() % 200);
        if (rng() % 3 == 0) {
            side.erase(price);
            ref.erase(price);
        } else {
            side.find_or_insert(price).total += 1;
            ref[price] += 1;
        }
        const me::itch::PxLevel* lv = side.find(price);
        auto it = ref.find(price);
        CHECK_EQ(lv != nullptr, it != ref.end());
        if (lv && it != ref.end()) CHECK_EQ(lv->total, it->second);
        if (i % 500 == 0) {
            CHECK_EQ(side.size(), ref.size());
            std::size_t k = 0;
            for (auto [p, total] : ref) {
                CHECK_EQ(side.at(k).price, p);
                CHECK_EQ(side.at(k).total, total);
                ++k;
            }
        }
    }
}

}  // namespace

TEST(level_side_bids_match_std_map) { check_level_side_against_map<std::greater<std::uint32_t>>(true, 3); }

TEST(level_side_asks_match_std_map) { check_level_side_against_map<std::less<std::uint32_t>>(false, 4); }
