#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "check.hpp"
#include "me/map_book.hpp"
#include "me/order_book.hpp"
#include "me/wire.hpp"
#include "recording_listener.hpp"

using namespace me;
using Log = std::vector<std::string>;
using Book = OrderBook<test::RecordingListener>;

namespace {
struct Fixture {
    Log log;
    Book book{1000, test::RecordingListener{&log}};
};
}  // namespace

TEST(limit_rests_when_nothing_to_match) {
    Fixture f;
    CHECK_EQ(f.book.submit(1, Side::Buy, OrderType::Limit, 100, 10), 0);
    CHECK_EQ(f.book.best_bid(), 100);
    CHECK_EQ(f.book.best_ask(), 0);
    CHECK_EQ(f.book.quantity_at(Side::Buy, 100), 10);
    CHECK((f.log == Log{"accept 1 B LMT 100x10", "rest 1 B 100x10"}));
}

TEST(price_time_priority_within_level) {
    Fixture f;
    f.book.submit(1, Side::Sell, OrderType::Limit, 101, 5);
    f.book.submit(2, Side::Sell, OrderType::Limit, 101, 5);
    f.book.submit(3, Side::Sell, OrderType::Limit, 100, 5);
    f.log.clear();
    CHECK_EQ(f.book.submit(9, Side::Buy, OrderType::Limit, 101, 12), 12);
    CHECK((f.log == Log{"accept 9 B LMT 101x12", "trade 9<-3 B 100x5", "trade 9<-1 B 101x5", "trade 9<-2 B 101x2"}));
    CHECK_EQ(f.book.quantity_at(Side::Sell, 101), 3);
    CHECK((f.book.queue_at(Side::Sell, 101) == std::vector<OrderId>{2}));
}

TEST(trades_print_at_maker_price) {
    Fixture f;
    f.book.submit(1, Side::Buy, OrderType::Limit, 105, 4);
    f.log.clear();
    f.book.submit(2, Side::Sell, OrderType::Limit, 100, 4);
    CHECK((f.log == Log{"accept 2 S LMT 100x4", "trade 2<-1 S 105x4"}));
    CHECK_EQ(f.book.resting_orders(), 0u);
}

TEST(partial_fill_rests_remainder) {
    Fixture f;
    f.book.submit(1, Side::Sell, OrderType::Limit, 100, 3);
    CHECK_EQ(f.book.submit(2, Side::Buy, OrderType::Limit, 100, 10), 3);
    CHECK_EQ(f.book.best_bid(), 100);
    CHECK_EQ(f.book.best_ask(), 0);
    CHECK_EQ(f.book.quantity_at(Side::Buy, 100), 7);
}

TEST(sweep_stops_at_limit) {
    Fixture f;
    for (int i = 0; i < 5; ++i) f.book.submit(10 + i, Side::Sell, OrderType::Limit, 100 + i, 1);
    CHECK_EQ(f.book.submit(1, Side::Buy, OrderType::Limit, 102, 10), 3);
    CHECK_EQ(f.book.best_ask(), 103);
    CHECK_EQ(f.book.best_bid(), 102);
}

TEST(market_order_takes_everything_then_cancels_rest) {
    Fixture f;
    f.book.submit(1, Side::Buy, OrderType::Limit, 99, 2);
    f.book.submit(2, Side::Buy, OrderType::Limit, 50, 2);
    f.log.clear();
    CHECK_EQ(f.book.submit(3, Side::Sell, OrderType::Market, 0, 10), 4);
    CHECK((f.log == Log{"accept 3 S MKT 0x10", "trade 3<-1 S 99x2", "trade 3<-2 S 50x2", "cancel 3 6 remainder"}));
    CHECK_EQ(f.book.best_bid(), 0);
}

TEST(cancel_from_middle_of_queue) {
    Fixture f;
    for (OrderId id = 1; id <= 3; ++id) f.book.submit(id, Side::Buy, OrderType::Limit, 100, 1);
    CHECK(f.book.cancel(2));
    CHECK((f.book.queue_at(Side::Buy, 100) == std::vector<OrderId>{1, 3}));
    CHECK(f.book.cancel(1));
    CHECK(f.book.cancel(3));
    CHECK_EQ(f.book.best_bid(), 0);
    CHECK(!f.book.cancel(3));
    CHECK(f.log.back() == "reject 3 unknown_id");
}

TEST(best_price_moves_when_level_empties) {
    Fixture f;
    f.book.submit(1, Side::Sell, OrderType::Limit, 100, 1);
    f.book.submit(2, Side::Sell, OrderType::Limit, 140, 1);
    f.book.cancel(1);
    CHECK_EQ(f.book.best_ask(), 140);
    f.book.cancel(2);
    CHECK_EQ(f.book.best_ask(), 0);
}

TEST(input_validation) {
    Fixture f;
    f.book.submit(1, Side::Buy, OrderType::Limit, 100, 0);
    f.book.submit(2, Side::Buy, OrderType::Limit, 0, 5);
    f.book.submit(3, Side::Buy, OrderType::Limit, 1001, 5);  // above max_price
    f.book.submit(4, Side::Buy, OrderType::Limit, 100, 5);
    f.book.submit(4, Side::Buy, OrderType::Limit, 100, 5);
    CHECK((f.log == Log{"reject 1 bad_qty", "reject 2 bad_px", "reject 3 bad_px", "accept 4 B LMT 100x5",
                        "rest 4 B 100x5", "reject 4 dup_id"}));
}

// Quantities above kMaxQty are refused on submit and modify. Before the cap,
// two orders of 2^62 lots at one price summed past 2^63 in the level total
// (signed overflow), and a FOK walking those levels overflowed the same way.
TEST(quantity_above_the_cap_is_rejected) {
    Fixture f;
    const Qty big = Qty{1} << 62;
    f.book.submit(1, Side::Sell, OrderType::Limit, 100, big);
    f.book.submit(2, Side::Sell, OrderType::Limit, 100, big);
    f.book.submit(3, Side::Sell, OrderType::Limit, 100, kMaxQty + 1);
    CHECK((f.log == Log{"reject 1 bad_qty", "reject 2 bad_qty", "reject 3 bad_qty"}));
    CHECK_EQ(f.book.quantity_at(Side::Sell, 100), 0);

    f.log.clear();
    f.book.submit(4, Side::Sell, OrderType::Limit, 100, kMaxQty);  // the cap itself is fine
    f.book.submit(5, Side::Sell, OrderType::Limit, 100, kMaxQty);
    CHECK_EQ(f.book.quantity_at(Side::Sell, 100), 2 * kMaxQty);
    CHECK(!f.book.modify(4, 100, kMaxQty + 1));
    CHECK(!f.book.modify(4, 101, big));
    CHECK(f.log.back() == "reject 4 bad_qty");
    CHECK_EQ(f.book.quantity_at(Side::Sell, 100), 2 * kMaxQty);
    CHECK_EQ(f.book.submit(6, Side::Buy, OrderType::FOK, 100, kMaxQty), kMaxQty);
    CHECK_EQ(f.book.quantity_at(Side::Sell, 100), kMaxQty);
    CHECK(f.book.check_invariants());
}

// depth(side, n) is the best n levels, best first. Every other caller asks for 1,000,000 levels, more
// than any test book holds, so a walk that stopped one level late (or, in MapBook, checked the count
// after taking a level) passed them all and gave n + 1 levels, one even for n = 0. The asks are spread
// past a 4,096 tick bitmap summary word so the ladder's walk has to cross one.
TEST(depth_returns_only_the_best_n_levels) {
    auto check = [](auto& b) {
        b.submit(1, Side::Buy, OrderType::Limit, 100, 3);
        b.submit(2, Side::Buy, OrderType::Limit, 100, 4);
        b.submit(3, Side::Buy, OrderType::Limit, 98, 5);
        b.submit(4, Side::Buy, OrderType::Limit, 5, 6);
        b.submit(5, Side::Sell, OrderType::Limit, 9'000, 7);
        b.submit(6, Side::Sell, OrderType::Limit, 101, 8);
        b.submit(7, Side::Sell, OrderType::Limit, 4'500, 9);
        auto same = [](const std::vector<LevelInfo>& got, std::vector<LevelInfo> want) {
            if (got.size() != want.size()) return false;
            for (std::size_t i = 0; i < got.size(); ++i)
                if (got[i].price != want[i].price || got[i].qty != want[i].qty || got[i].orders != want[i].orders)
                    return false;
            return true;
        };
        CHECK(b.depth(Side::Buy, 0).empty());
        CHECK(b.depth(Side::Sell, 0).empty());
        CHECK(same(b.depth(Side::Buy, 1), {{100, 7, 2}}));
        CHECK(same(b.depth(Side::Buy, 2), {{100, 7, 2}, {98, 5, 1}}));
        CHECK(same(b.depth(Side::Sell, 2), {{101, 8, 1}, {4'500, 9, 1}}));
        CHECK(same(b.depth(Side::Buy, 3), {{100, 7, 2}, {98, 5, 1}, {5, 6, 1}}));
        CHECK(same(b.depth(Side::Sell, 10), {{101, 8, 1}, {4'500, 9, 1}, {9'000, 7, 1}}));
    };
    OrderBook<> ladder(10'000);
    check(ladder);
    MapBook<> map(10'000);
    check(map);
}

// quantity_at and queue_at take any price, and one off the ladder is simply not a level: 0 and nothing.
// Every caller asked about a price an order had rested at, so dropping their valid_price guard passed
// every test, and a query for price 0, -1 or max_price + 1 read outside the ladder (std::vector index
// -1 is 2^64 - 1) instead of answering. Orders rest on the first and last tick, next to those prices.
TEST(queries_for_a_price_off_the_ladder_answer_nothing) {
    Fixture f;
    f.book.submit(1, Side::Buy, OrderType::Limit, 1, 3);
    f.book.submit(2, Side::Sell, OrderType::Limit, 1000, 4);
    f.log.clear();
    for (Side s : {Side::Buy, Side::Sell}) {
        for (Price p : {Price{0}, Price{-1}, Price{1001}, std::numeric_limits<Price>::max(),
                        std::numeric_limits<Price>::min()}) {
            CHECK_EQ(f.book.quantity_at(s, p), 0);
            CHECK(f.book.queue_at(s, p).empty());
        }
    }
    CHECK_EQ(f.book.quantity_at(Side::Buy, 1), 3);  // the ends of the ladder themselves still answer
    CHECK_EQ(f.book.quantity_at(Side::Sell, 1000), 4);
    CHECK((f.book.queue_at(Side::Buy, 1) == std::vector<OrderId>{1}));
    CHECK((f.book.queue_at(Side::Sell, 1000) == std::vector<OrderId>{2}));
    CHECK(f.log.empty());  // a query is not an event
    CHECK(f.book.check_invariants());
}

// A book sized for zero orders must still work (its id map used to hash with
// an undefined 64 bit shift).
TEST(book_with_zero_expected_orders) {
    me::OrderBook<> b(100, {}, 0);
    b.submit(1, me::Side::Sell, me::OrderType::Limit, 50, 10);
    b.submit(2, me::Side::Buy, me::OrderType::Limit, 50, 4);
    CHECK_EQ(b.quantity_at(me::Side::Sell, 50), 6);
    CHECK(b.cancel(1));
    CHECK_EQ(b.resting_orders(), 0u);
    CHECK(b.check_invariants());
}

// A max_price below 1 used to build a book that quietly rejected every order
// as InvalidPrice (or, far enough below, failed inside std::vector), and one
// near 2^63 overflowed max_price + 1, the empty ask sentinel. Both books now
// refuse it up front; the smallest real ladder still works.
TEST(book_refuses_a_max_price_it_cannot_hold) {
    auto throws = [](auto make) {
        try {
            make();
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    for (me::Price p : {me::Price{0}, me::Price{-1}, me::Price{-200}}) {
        CHECK(throws([p] { me::OrderBook<> b(p); }));
        CHECK(throws([p] { me::MapBook<> b(p); }));
    }
    CHECK(throws([] { me::OrderBook<> b(std::numeric_limits<me::Price>::max()); }));

    me::OrderBook<> one(1, {}, 4);
    CHECK_EQ(one.submit(1, me::Side::Sell, me::OrderType::Limit, 1, 5), 0);
    CHECK_EQ(one.submit(2, me::Side::Buy, me::OrderType::Limit, 1, 5), 5);
    CHECK_EQ(one.resting_orders(), 0u);
    CHECK(one.check_invariants());
}

// A wire command is raw bytes copied off the ring, so its enum fields can hold
// any byte. A side byte of 2 used to be applied as a sell (every check is
// "== Buy ? ... : ..."), leaving an order whose side is neither on the ask
// ladder, and an order type byte past PostOnly ran as an IOC. Such commands
// are refused before they reach the book; good ones still apply.
TEST(wire_apply_refuses_out_of_range_enum_bytes) {
    Fixture f;
    auto cmd = [](std::uint8_t msg, std::uint8_t side, std::uint8_t type, OrderId id) {
        wire::Command c{};
        std::uint8_t head[3] = {msg, side, type};
        std::memcpy(&c, head, sizeof head);  // as if decoded from a corrupt or foreign buffer
        c.qty = 5;
        c.id = id;
        c.price = 100;
        return c;
    };
    CHECK(!wire::apply(f.book, cmd(1, 2, 0, 1)));     // side 2
    CHECK(!wire::apply(f.book, cmd(1, 255, 0, 2)));   // side 255
    CHECK(!wire::apply(f.book, cmd(1, 1, 5, 3)));     // type past PostOnly
    CHECK(!wire::apply(f.book, cmd(0, 0, 0, 4)));     // no such message
    CHECK(!wire::apply(f.book, cmd(4, 0, 0, 5)));
    CHECK(f.log.empty());
    CHECK_EQ(f.book.resting_orders(), 0u);

    CHECK(wire::apply(f.book, cmd(1, 1, 0, 6)));      // a good sell limit
    CHECK_EQ(f.book.quantity_at(Side::Sell, 100), 5);
    CHECK(wire::apply(f.book, cmd(3, 7, 9, 6)));      // a modify or cancel only needs a valid message byte
    CHECK(f.log.back() == "modify 6 100x5");
    CHECK(wire::apply(f.book, cmd(2, 0, 0, 6)));      // cancel
    CHECK_EQ(f.book.resting_orders(), 0u);
    CHECK(f.book.check_invariants());
}
