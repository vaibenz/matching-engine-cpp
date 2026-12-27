#include <random>
#include <unordered_map>

#include "check.hpp"
#include "me/id_map.hpp"

using me::IdMap;

TEST(id_map_basic) {
    IdMap m(4);
    m.insert(10, 1);
    m.insert(20, 2);
    CHECK_EQ(m.find(10), 1u);
    CHECK_EQ(m.find(30), me::kNil);
    CHECK(m.erase(10));
    CHECK(!m.erase(10));
    CHECK_EQ(m.find(20), 2u);
    CHECK_EQ(m.size(), 1u);
}

// Random inserts and erases against std::unordered_map, with a tiny table
// so it grows several times and clusters wrap around the end.
TEST(id_map_matches_unordered_map) {
    std::mt19937_64 rng(7);
    IdMap m(2);
    std::unordered_map<std::uint64_t, std::uint32_t> ref;
    for (int i = 0; i < 200'000; ++i) {
        std::uint64_t k = rng() % 5000;
        if (rng() % 3 == 0) {
            CHECK_EQ(m.erase(k), ref.erase(k) == 1);
        } else if (!ref.count(k)) {
            auto v = static_cast<std::uint32_t>(rng() % 1'000'000);
            m.insert(k, v);
            ref[k] = v;
        }
        if (i % 1000 == 0) {
            for (auto [key, val] : ref) CHECK_EQ(m.find(key), val);
            CHECK_EQ(m.size(), ref.size());
        }
    }
}

// expected = 0 (or a book built with expected_orders = 0) used to make a one
// slot table, and a one slot table has shift_ = 64: the hash shifted a 64 bit
// value by 64, which is undefined and on x86 indexes far outside the table.
TEST(id_map_zero_expected_size) {
    IdMap m(0);
    CHECK_EQ(m.find(1), me::kNil);
    CHECK(!m.erase(1));
    for (std::uint64_t k = 1; k <= 100; ++k) m.insert(k, static_cast<std::uint32_t>(k * 3));
    for (std::uint64_t k = 1; k <= 100; ++k) CHECK_EQ(m.find(k), static_cast<std::uint32_t>(k * 3));
    CHECK(m.erase(50));
    CHECK_EQ(m.find(50), me::kNil);
    CHECK_EQ(m.size(), 99u);
}

// The test above lets the table grow to thousands of slots, so a cluster that
// runs off the end of the table and on from slot 0 is rare in it, and the
// backward shift that erase does across that wrap was never checked: comparing
// home <= hole instead of the probe distances passed every test, and it leaves
// an entry whose home is near the end beyond a hole its probe stops at, so a
// resting order could no longer be found to cancel. Here the table stays at
// eight slots (never more than four live keys, so it never grows) and every key
// is looked up after every step, so clusters wrap the end constantly.
TEST(id_map_erase_across_the_end_of_a_small_table) {
    std::mt19937_64 rng(11);
    IdMap m(4);
    std::unordered_map<std::uint64_t, std::uint32_t> ref;
    std::uint64_t bad = 0;
    for (int i = 0; i < 200'000; ++i) {
        const std::uint64_t k = rng() % 64;
        if (ref.count(k)) {
            if (!m.erase(k)) ++bad;
            ref.erase(k);
        } else if (ref.size() < 4) {
            const auto v = static_cast<std::uint32_t>(i);
            m.insert(k, v);
            ref[k] = v;
        }
        for (std::uint64_t key = 0; key < 64; ++key) {
            auto it = ref.find(key);
            if (m.find(key) != (it == ref.end() ? me::kNil : it->second)) ++bad;
        }
        if (m.size() != ref.size()) ++bad;
    }
    CHECK_EQ(bad, 0u);
}
