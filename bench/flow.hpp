#pragma once
// Order flow generator, a line by line port of Benchmark.generate() in
// vaibenz/order-book-engine (Java). Same RNG, same scratch book semantics,
// so the same seed gives the same command stream.
//
// Mix: ~55% limit orders near the touch, 25% cancels of live orders,
// 10% modifies, 7% IOC, 3% market, around a random walk mid price.
#include <charconv>
#include <cstdint>
#include <string>
#include <vector>

#include "java_random.hpp"
#include "me/order_book.hpp"

namespace me::bench {

enum class Kind : std::uint8_t { Submit, Cancel, Modify };

struct Command {
    Kind kind;
    Side side;
    OrderType type;
    OrderId id;
    Price price;
    Qty qty;
};

inline constexpr Price kMaxPrice = 1 << 15;

// Reads the optional [commands] [seed] arguments that bench and pipeline take
// (2,000,000 and 42 when left out). They were read with strtoull and strtoll,
// so "0" or a typo like "2M" meant zero commands and both tools then read the
// latency of an empty run past the end of a vector and crashed, "-5" meant
// 2^64 - 5 commands, and a mistyped seed quietly became seed 0, a different
// stream from the one the trade counts are quoted for. Now the count must be a
// positive whole number and the seed a whole number (any 64 bit value, as
// java.util.Random takes a long). Returns "" or why the arguments were refused.
// The count is also capped at kMaxCommands: generate() picks a live order with
// next_int(int32 size of its id list), which wraps past 2^31 - 1 ids, and a
// count like 2^64 - 1 (what "-5" used to become) or a few zeros too many made
// generate() throw std::length_error or std::bad_alloc out of main, so both
// tools aborted with a core dump instead of a usage message.
inline constexpr std::size_t kMaxCommands = 2'147'483'647;

inline std::string parse_args(int argc, char** argv, std::size_t& n, std::int64_t& seed) {
    n = 2'000'000;
    seed = 42;
    if (argc > 3) return "too many arguments";
    auto whole = [](const char* s, auto& out) {
        const char* end = s + std::char_traits<char>::length(s);
        auto [p, ec] = std::from_chars(s, end, out);
        return ec == std::errc() && p == end && p != s;
    };
    if (argc > 1 && (!whole(argv[1], n) || n == 0))
        return std::string("the command count must be a positive whole number, not ") + argv[1];
    if (n > kMaxCommands)
        return std::string("the command count must be at most 2147483647, not ") + argv[1];
    if (argc > 2 && !whole(argv[2], seed)) return std::string("the seed must be a whole number, not ") + argv[2];
    return "";
}

inline Price passive_price(Side s, Price mid, JavaRandom& rnd) {
    Price off = 1 + rnd.next_int(20);
    return s == Side::Buy ? mid - off : mid + off;
}

inline Price aggressive_price(Side s, Price mid, JavaRandom& rnd) {
    Price off = rnd.next_int(5);
    return s == Side::Buy ? mid + off : mid - off;
}

template <class Book>
inline OrderId pick_live(const Book& book, std::vector<OrderId>& ids, JavaRandom& rnd) {
    for (int tries = 0; tries < 8 && !ids.empty(); ++tries) {
        auto idx = static_cast<std::size_t>(rnd.next_int(static_cast<std::int32_t>(ids.size())));
        OrderId c = ids[idx];
        if (book.find(c)) return c;
        ids[idx] = ids.back();
        ids.pop_back();
    }
    return 0;  // java returns null here; ids start at 1 so 0 is free
}

inline std::vector<Command> generate(std::size_t n, std::int64_t seed) {
    JavaRandom rnd(seed);
    OrderBook<> scratch(kMaxPrice, {}, 1 << 18);
    std::vector<OrderId> submitted;
    std::vector<Command> out(n);
    Price mid = 10'000;
    OrderId next_id = 1;

    for (std::size_t i = 0; i < n; ++i) {
        if (rnd.next_int(100) < 5) mid = std::max<Price>(100, mid + rnd.next_int(3) - 1);
        const int roll = rnd.next_int(100);
        const OrderId target = roll >= 55 && roll < 90 ? pick_live(scratch, submitted, rnd) : 0;
        Command& c = out[i];

        if (target != 0 && roll < 80) {
            c = {Kind::Cancel, Side::Buy, OrderType::Limit, target, 0, 0};
            scratch.cancel(target);
        } else if (target != 0) {
            const Order* o = scratch.find(target);
            Price np = rnd.next_bool() ? o->price : passive_price(o->side, mid, rnd);
            Qty nq = 1 + rnd.next_int(100);
            c = {Kind::Modify, Side::Buy, OrderType::Limit, target, np, nq};
            scratch.modify(target, np, nq);
        } else {
            Side s = rnd.next_bool() ? Side::Buy : Side::Sell;
            OrderType t;
            Price p;
            if (roll >= 97) {
                t = OrderType::Market;
                p = 0;
            } else if (roll >= 90) {
                t = OrderType::IOC;
                p = aggressive_price(s, mid, rnd);
            } else {
                t = OrderType::Limit;
                p = rnd.next_int(10) == 0 ? aggressive_price(s, mid, rnd) : passive_price(s, mid, rnd);
            }
            Qty q = 1 + rnd.next_int(100);
            OrderId oid = next_id++;
            c = {Kind::Submit, s, t, oid, p, q};
            scratch.submit(oid, s, t, p, q);
            if (t == OrderType::Limit) submitted.push_back(oid);
        }
    }
    return out;
}

template <class Book>
inline void apply(Book& book, const Command& c) {
    switch (c.kind) {
        case Kind::Submit: book.submit(c.id, c.side, c.type, c.price, c.qty); break;
        case Kind::Cancel: book.cancel(c.id); break;
        case Kind::Modify: book.modify(c.id, c.price, c.qty); break;
    }
}

}  // namespace me::bench
