// The market making backtest's fill model, on hand written feeds where the
// right answer can be worked out on paper: queue position, fills from behind,
// trade throughs, latency, inventory limits and markouts, on both the bid and
// the ask.
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "check.hpp"
#include "me/itch/backtest.hpp"
#include "me/itch/book_builder.hpp"
#include "me/itch/engine_feed.hpp"
#include "me/itch/writer.hpp"

using namespace me::itch;

namespace {

constexpr std::uint64_t kOpen = 34'200'000'000'000ULL;  // 09:30:00
constexpr std::uint64_t us = 1'000;

struct Harness {
    Writer w;
    BookBuilder<MarketMaker> b;
    explicit Harness(MmConfig cfg) : b(MarketMaker(cfg, {"TEST"})) { w.stock_directory(1, 1, "TEST"); }

    void run() {
        Framer::each(w.buffer().data(), w.buffer().size(), [&](const Message& m) { b.on(m); });
        w.clear();
    }
    const MarketMaker::State& st() { return b.observer().states().at(0); }
};

MmConfig config() {
    MmConfig c;
    c.lot = 100;
    c.max_inventory = 1000;
    c.latency_ns = 10 * us;
    c.rebate_per_share = 0;
    return c;
}

}  // namespace

// Bid 10.00 has 300 shares from two orders when we join. We only fill after both
// are gone and the aggressor reaches an order that arrived after us.
TEST(backtest_respects_queue_position) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'B', 200, "TEST", 100'000);
    h.w.add(t + 2, 1, 3, 'S', 100, "TEST", 100'500);  // two sided: we decide to quote
    h.w.add(t + 100 * us, 1, 4, 'B', 100, "TEST", 100'000);  // arrives after our quote went live: behind us
    h.run();
    auto& bid = h.st().bid;
    CHECK(bid.live);
    CHECK_EQ(bid.price, 100'000u);
    CHECK_EQ(bid.ahead, 300u);

    h.w.executed(t + 200 * us, 1, 1, 100, 1);  // ahead goes 300 -> 200
    h.w.cancel(t + 210 * us, 1, 2, 50);        // 200 -> 150
    h.run();
    CHECK_EQ(h.st().bid.ahead, 150u);
    CHECK_EQ(h.st().inventory, 0);

    h.w.remove(t + 220 * us, 1, 2);            // 150 -> 0: we are at the front
    h.w.executed(t + 230 * us, 1, 4, 60, 2);   // aggressor reaches order 4, behind us: it would have hit us first
    h.run();
    CHECK_EQ(h.st().inventory, 60);
    CHECK_EQ(h.st().fills.size(), 1u);
    CHECK_EQ(h.st().fills[0].price, 100'000u);
}

// Only orders that were resting before us count as ahead. A cancel of an order
// behind us must not move us up, and a replace of an order ahead of us must: the
// replaced order goes to the back of the queue, behind us.
TEST(backtest_only_orders_ahead_of_us_move_us_up_the_queue) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 200, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);           // two sided: we decide to quote
    h.w.add(t + 100 * us, 1, 3, 'B', 100, "TEST", 100'000);    // our bid is live by now: this one is behind us
    h.run();
    CHECK(h.st().bid.live);
    CHECK_EQ(h.st().bid.ahead, 200u);

    h.w.cancel(t + 200 * us, 1, 3, 50);  // part of the order behind us goes away
    h.run();
    CHECK_EQ(h.st().bid.ahead, 200u);    // still 200 ahead of us

    h.w.replace(t + 300 * us, 1, 1, 4, 200, 100'000);  // order 1 is ahead of us, and loses its priority
    h.run();
    CHECK_EQ(h.st().bid.ahead, 0u);
    CHECK_EQ(h.st().inventory, 0);

    h.w.executed(t + 400 * us, 1, 3, 30, 1);  // the aggressor reaches order 3, behind us: it hits us first
    h.run();
    CHECK_EQ(h.st().inventory, 30);
    CHECK_EQ(h.st().bid.remaining, 70u);
}

// The last order to join our level before our quote reaches the exchange is ahead
// of us too: its sequence number is the quote's join_seq itself, so it is matched
// by the "<=" and not by a "<". Every other test had an ask as the last add before
// the quote went live, so a "<" passed them all and a cancel of that bid left its
// shares counted ahead of us for the rest of the quote's life.
TEST(backtest_the_order_that_joined_just_before_us_is_ahead_of_us) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);          // two sided: we decide to quote
    h.w.add(t + 2, 1, 3, 'B', 100, "TEST", 100'000);          // joins while our quote is on its way
    h.w.add(t + 100 * us, 1, 4, 'S', 100, "TEST", 100'500);   // our quote went live just before this
    h.run();
    CHECK(h.st().bid.live);
    CHECK_EQ(h.st().bid.ahead, 200u);  // orders 1 and 3

    h.w.remove(t + 200 * us, 1, 3);    // the order that joined last before us leaves
    h.run();
    CHECK_EQ(h.st().bid.ahead, 100u);

    h.w.add(t + 300 * us, 1, 5, 'B', 100, "TEST", 100'000);   // behind us
    h.w.remove(t + 400 * us, 1, 1);                           // the last order ahead of us leaves
    h.w.executed(t + 500 * us, 1, 5, 40, 1);                  // so the aggressor would have hit us first
    h.run();
    CHECK_EQ(h.st().bid.ahead, 0u);
    CHECK_EQ(h.st().inventory, 40);
}

// An execution that reports more shares than its order had (an overfill, which the
// builder counts as a feed anomaly) traded only what was resting, so only that
// leaves the queue ahead of us. The builder hands the observer the shares it
// actually took; no test fed the backtest an overfill, so handing on the reported
// count instead passed them all, and here it emptied the queue ahead of us while
// order 2's 200 shares were still in front, so a trade with order 4, behind us,
// filled us for 60 shares the aggressor never reached us with.
TEST(backtest_an_overfilled_execution_moves_us_up_only_by_the_shares_resting) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'B', 200, "TEST", 100'000);
    h.w.add(t + 2, 1, 3, 'S', 100, "TEST", 100'500);          // two sided: we decide to quote
    h.w.add(t + 100 * us, 1, 4, 'B', 100, "TEST", 100'000);   // our bid is live by now: this one is behind us
    h.run();
    CHECK(h.st().bid.live);
    CHECK_EQ(h.st().bid.ahead, 300u);

    h.w.executed(t + 200 * us, 1, 1, 500, 1);  // 500 reported, only order 1's 100 were resting
    h.run();
    CHECK_EQ(h.b.stats().overfill, 1u);
    CHECK_EQ(h.st().bid.ahead, 200u);          // order 2 is still ahead of us

    h.w.executed(t + 300 * us, 1, 4, 60, 2);   // order 4 trading first uses up queue ahead of us, it does not reach us
    h.run();
    CHECK_EQ(h.st().inventory, 0);
    CHECK(h.st().fills.empty());
    CHECK_EQ(h.st().bid.ahead, 140u);
}

// A quote filled in full is gone from the exchange, so the strategy must post a
// new lot at the same touch, at the back of the queue. Every fill test either left
// the quote partly filled or ended there, so a fill that never marked a fully
// filled quote as no longer live passed them all: the empty quote still looked
// like it was resting at the touch, and the side never quoted again until the
// touch moved.
TEST(backtest_a_fully_filled_quote_is_posted_again_at_the_same_touch) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);          // two sided: we decide to quote
    h.w.add(t + 100 * us, 1, 3, 'B', 300, "TEST", 100'000);   // our bid is live by now: behind us
    h.w.remove(t + 200 * us, 1, 1);                           // nothing ahead of us
    h.run();
    CHECK(h.st().bid.live);
    CHECK_EQ(h.st().bid.ahead, 0u);
    const std::uint64_t updates = h.st().quote_updates;

    h.w.executed(t + 300 * us, 1, 3, 150, 1);  // reaches order 3: our whole lot goes first
    h.run();
    CHECK_EQ(h.st().inventory, 100);
    CHECK(!h.st().bid.live);
    CHECK(h.st().bid.pending());               // a new lot is on its way to the same touch
    CHECK_EQ(h.st().bid.target(), 100'000u);
    CHECK_EQ(h.st().quote_updates, updates + 1);

    h.w.add(t + 400 * us, 1, 4, 'S', 100, "TEST", 100'500);  // the new lot is live by now
    h.run();
    CHECK(h.st().bid.live);
    CHECK_EQ(h.st().bid.remaining, 100u);
    CHECK_EQ(h.st().bid.ahead, 150u);          // what is left of order 3 is ahead of it

    h.w.executed(t + 500 * us, 1, 3, 150, 2);  // order 3 goes: still nothing behind us to reach
    h.run();
    CHECK_EQ(h.st().inventory, 100);
    CHECK_EQ(h.st().bid.ahead, 0u);
}

// A U is one change to the book, not a delete and then an add. Order 1 is alone
// at the bid, ahead of us, and is replaced at the same price. Taken in two
// halves, the bid level emptied in between, so the quote was steered away and
// back: two quote updates, and once they reached the exchange the quote was
// pulled from the front of the queue and re-joined behind the new order 4, so
// the trade against order 4 missed us.
TEST(backtest_a_replace_alone_at_the_touch_keeps_our_place) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);           // two sided: we decide to quote
    h.w.add(t + 100 * us, 1, 3, 'S', 100, "TEST", 100'500);    // our quotes are live by now
    h.run();
    CHECK(h.st().bid.live);
    CHECK_EQ(h.st().bid.ahead, 100u);
    const std::uint64_t updates = h.st().quote_updates;

    h.w.replace(t + 200 * us, 1, 1, 4, 100, 100'000);  // order 1 loses its priority: now behind us
    h.run();
    CHECK(h.st().bid.live);
    CHECK(!h.st().bid.pending());
    CHECK_EQ(h.st().bid.ahead, 0u);
    CHECK_EQ(h.st().quote_updates, updates);  // the touch never moved

    h.w.executed(t + 300 * us, 1, 4, 30, 1);  // the aggressor reaches order 4, behind us: it hits us first
    h.run();
    CHECK_EQ(h.st().inventory, 30);
    CHECK_EQ(h.st().bid.remaining, 70u);

    h.w.replace(t + 400 * us, 1, 4, 5, 70, 100'100);  // order 4, alone at the bid, moves up a cent
    h.run();
    CHECK_EQ(h.st().quote_updates, updates + 1);  // one move to follow it, not a step down first
    CHECK(h.st().bid.pending());
    CHECK_EQ(h.st().bid.target(), 100'100u);
}

TEST(backtest_trade_through_fills_completely) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 500, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'B', 300, "TEST", 99'900);
    h.w.add(t + 2, 1, 3, 'S', 100, "TEST", 100'500);
    h.run();
    h.w.executed(t + 100 * us, 1, 1, 500, 1);  // the whole level goes...
    h.w.executed(t + 101 * us, 1, 2, 10, 2);   // ...and the next one trades: the aggressor went through our price
    h.run();
    CHECK_EQ(h.st().inventory, 100);
}

// An execution for zero shares is a feed anomaly, not a trade. Reported at a
// price worse than our bid it used to read as a sweep through our level and
// fill the whole quote, though nothing traded at all.
TEST(backtest_zero_share_execution_is_not_a_trade_through) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 500, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'B', 300, "TEST", 99'900);
    h.w.add(t + 2, 1, 3, 'S', 100, "TEST", 100'500);
    h.run();
    h.w.executed(t + 100 * us, 1, 2, 0, 1);                       // below our bid, for nothing
    h.w.executed_with_price(t + 101 * us, 1, 2, 0, 2, 99'900);    // the same with a price
    h.run();
    CHECK_EQ(h.st().inventory, 0);
    CHECK(h.st().fills.empty());
    CHECK(h.st().bid.live);
    CHECK_EQ(h.b.stats().zero_shares, 2u);
    CHECK_EQ(h.b.order(2)->shares, 300u);
}

// The ask side mirrors the bid side, and every test above quotes only the bid,
// so a slip in a sell side comparison would go unnoticed. Ask 10.05 has 300
// shares from two orders when we join: we sell only once both are gone and the
// aggressor reaches an order that arrived after us.
TEST(backtest_ask_respects_queue_position) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'S', 100, "TEST", 100'500);
    h.w.add(t + 1, 1, 2, 'S', 200, "TEST", 100'500);
    h.w.add(t + 2, 1, 3, 'B', 100, "TEST", 100'000);       // two sided: we decide to quote
    h.w.add(t + 100 * us, 1, 4, 'S', 100, "TEST", 100'500);  // arrives after our quote went live: behind us
    h.run();
    auto& ask = h.st().ask;
    CHECK(ask.live);
    CHECK_EQ(ask.price, 100'500u);
    CHECK_EQ(ask.ahead, 300u);

    h.w.executed(t + 200 * us, 1, 1, 100, 1);  // ahead goes 300 -> 200
    h.w.cancel(t + 210 * us, 1, 2, 50);        // 200 -> 150
    h.run();
    CHECK_EQ(h.st().ask.ahead, 150u);
    CHECK_EQ(h.st().inventory, 0);

    h.w.remove(t + 220 * us, 1, 2);            // 150 -> 0: we are at the front
    h.w.executed(t + 230 * us, 1, 4, 60, 2);   // aggressor reaches order 4, behind us: it would have hit us first
    h.run();
    CHECK_EQ(h.st().inventory, -60);
    CHECK_EQ(h.st().fills.size(), 1u);
    if (!h.st().fills.empty()) {
        CHECK_EQ(h.st().fills[0].side, 'S');
        CHECK_EQ(h.st().fills[0].price, 100'500u);
    }
    CHECK_EQ(h.st().cash, std::int64_t{60} * 100'500);  // selling brings cash in
    CHECK_EQ(h.st().ask.remaining, 40u);
}

// A buyer who trades at an ask above ours went through our price on the way, so
// the whole quote fills.
TEST(backtest_ask_trade_through_fills_completely) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'S', 500, "TEST", 100'500);
    h.w.add(t + 1, 1, 2, 'S', 300, "TEST", 100'600);
    h.w.add(t + 2, 1, 3, 'B', 100, "TEST", 100'000);
    h.run();
    h.w.executed(t + 100 * us, 1, 1, 500, 1);  // the whole level goes...
    h.w.executed(t + 101 * us, 1, 2, 10, 2);   // ...and the next one up trades: the buyer went through our price
    h.run();
    CHECK_EQ(h.st().inventory, -100);
    CHECK_EQ(h.st().fills.size(), 1u);
    if (!h.st().fills.empty()) {
        CHECK_EQ(h.st().fills[0].side, 'S');
        CHECK_EQ(h.st().fills[0].price, 100'500u);
    }
}

TEST(backtest_latency_means_early_trades_miss_us) {
    MmConfig c = config();
    c.latency_ns = 500 * us;
    Harness h(c);
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'S', 100, "TEST", 100'500);
    h.w.add(t + 1, 1, 2, 'B', 100, "TEST", 100'000);  // we decide to quote now, live only 500 us later
    h.w.add(t + 2, 1, 3, 'B', 100, "TEST", 100'000);
    h.w.executed(t + 100 * us, 1, 2, 100, 1);
    h.w.executed(t + 200 * us, 1, 3, 100, 2);  // all before our quote reaches the exchange
    h.run();
    CHECK_EQ(h.st().inventory, 0);
    CHECK(!h.st().bid.live);
}

// A change reaches the exchange at decision + latency, and a message stamped that
// same nanosecond already finds it there: an order added then joins behind our
// bid. Every other feed put the next message well before or after the landing
// time, so applying only changes due strictly before the message passed them
// all. The bid then went live one message late, behind order 3, and the trade
// with order 3 after order 1 had gone did not fill it.
TEST(backtest_a_change_is_in_for_a_message_at_the_nanosecond_it_lands) {
    Harness h(config());  // 10 us latency
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);           // two sided: we decide to quote, in at t + 1 + 10 us
    h.w.add(t + 1 + 10 * us, 1, 3, 'B', 100, "TEST", 100'000); // the nanosecond our bid lands: behind us
    h.run();
    auto& bid = h.st().bid;
    CHECK(bid.live);
    CHECK(!bid.pending());
    CHECK_EQ(bid.price, 100'000u);
    CHECK_EQ(bid.ahead, 100u);
    CHECK(h.st().ask.live);
    CHECK_EQ(h.st().ask.price, 100'500u);

    h.w.executed(t + 50 * us, 1, 1, 100, 1);  // the only order ahead of us trades
    h.w.executed(t + 60 * us, 1, 3, 30, 2);   // and one behind us: it would have reached us first
    h.run();
    CHECK_EQ(h.st().inventory, 30);
    CHECK_EQ(h.st().fills.size(), 1u);
    if (!h.st().fills.empty()) CHECK_EQ(h.st().fills[0].price, 100'000u);
}

// A pull already on its way reaches the exchange on time, whatever we decide
// after it. The ask goes away, so the bid is pulled (effective at 300 us); 50 us
// later the ask is back and we decide to bid again (effective at 350 us). That
// second decision used to overwrite the pull, so the bid stayed live and kept its
// place until 350 us and was filled at 330 us by an order behind it.
TEST(backtest_a_later_decision_does_not_delay_a_pull_on_its_way) {
    MmConfig c = config();
    c.latency_ns = 100 * us;
    Harness h(c);
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);           // two sided: we decide to quote
    h.w.remove(t + 200 * us, 1, 2);                             // quotes live by now; no ask: pull both
    h.run();
    CHECK(h.st().bid.live);
    CHECK_EQ(h.st().bid.ahead, 100u);
    CHECK(h.st().bid.pending());
    CHECK_EQ(h.st().bid.target(), 0u);

    h.w.add(t + 250 * us, 1, 3, 'S', 100, "TEST", 100'500);    // two sided again: bid again, the pull still on its way
    h.w.add(t + 260 * us, 1, 4, 'B', 100, "TEST", 100'000);
    h.run();
    CHECK(h.st().bid.live);                                     // the pull has not reached the exchange yet
    CHECK_EQ(h.st().bid.target(), 100'000u);

    h.w.executed(t + 320 * us, 1, 1, 100, 1);                  // the pull is in: we are out of the queue
    h.w.executed(t + 330 * us, 1, 4, 50, 2);
    h.run();
    CHECK(!h.st().bid.live);
    CHECK_EQ(h.st().inventory, 0);
    CHECK(h.st().fills.empty());

    h.w.add(t + 400 * us, 1, 5, 'B', 100, "TEST", 99'900);     // the new bid is in, behind what is left of order 4
    h.run();
    CHECK(h.st().bid.live);
    CHECK(!h.st().bid.pending());
    CHECK_EQ(h.st().bid.price, 100'000u);
    CHECK_EQ(h.st().bid.ahead, 50u);
}

// Several changes can reach the exchange between two messages of a stock, and
// then the last one decided is the one in force. Here a better bid appears and
// goes again within the latency, so the bid is moved up to 10.01 (in at 210 us)
// and back to 10.00 (in at 215 us), and the next message, at 300 us, is an
// execution of order 1 at 10.00. Our bid is back at 10.00 behind orders 1 and 3
// by then, so that only moves it up the queue. No test had two changes due at
// once, so applying the first of them passed every test: the bid sat alone at
// 10.01, a price nobody was bidding, and the execution at 10.00 read as a trade
// through it and bought a whole lot.
TEST(backtest_the_last_of_several_changes_due_at_once_is_in_force) {
    Harness h(config());  // 10 us latency
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);           // two sided: we decide to quote
    h.w.add(t + 100 * us, 1, 3, 'B', 100, "TEST", 100'000);    // quotes live by now; order 3 is behind us
    h.w.add(t + 200 * us, 1, 4, 'B', 100, "TEST", 100'100);    // a better bid: move up to 10.01
    h.w.remove(t + 205 * us, 1, 4);                            // and it is gone: back to 10.00
    h.run();
    CHECK_EQ(h.st().bid.sent.size(), 2u);
    CHECK_EQ(h.st().bid.target(), 100'000u);

    h.w.executed(t + 300 * us, 1, 1, 100, 1);                  // both changes are in; order 1, ahead of us, trades
    h.run();
    auto& bid = h.st().bid;
    CHECK(bid.live);
    CHECK_EQ(bid.price, 100'000u);
    CHECK_EQ(bid.ahead, 100u);                                  // orders 1 and 3 were ahead: we went to the back
    CHECK_EQ(h.st().inventory, 0);
    CHECK(h.st().fills.empty());
}

// A latency so long the change never reaches the exchange must mean exactly
// that. ts + latency used to wrap past 2^64 to a time in the past, so the
// quote went live on the next message, as if there were no latency at all.
TEST(backtest_huge_latency_never_quotes) {
    MmConfig c = config();
    c.latency_ns = UINT64_MAX - 1000;
    Harness h(c);
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'S', 100, "TEST", 100'500);
    h.w.add(t + 1, 1, 2, 'B', 100, "TEST", 100'000);  // two sided: we decide to quote
    h.w.add(t + 100 * us, 1, 3, 'B', 100, "TEST", 100'000);
    h.w.executed(t + 200 * us, 1, 2, 100, 1);
    h.w.executed(t + 300 * us, 1, 3, 100, 2);  // the whole bid level trades
    h.run();
    CHECK(!h.st().bid.live);
    CHECK(h.st().bid.pending());
    CHECK_EQ(h.st().inventory, 0);
    CHECK(h.st().fills.empty());
}

// A quote reaches the exchange as a post only order. If the other side moved
// onto its price while it was on its way, resting it there would take
// liquidity, so it is rejected and never goes live. No test reached that
// check: without it the bid went live at the ask, a book locked by our own
// quote that no exchange would have accepted.
// Here the bid side empties after we decide to quote (so both quotes are
// pulled, but the pull arrives 1 us after the quotes), and a seller posts at
// 10.00, the price our bid is on its way to. The ask side mirrors it.
TEST(backtest_a_quote_that_would_take_when_it_arrives_is_rejected) {
    {
        Harness h(config());  // 10 us latency
        std::uint64_t t = kOpen;
        h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
        h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);       // two sided: quote 10.00 / 10.05, in at 10 us
        h.w.remove(t + 2 * us, 1, 1);                           // no bids: pull both, in at 12 us
        h.w.add(t + 3 * us, 1, 3, 'S', 100, "TEST", 100'000);  // a seller at our bid's price
        h.w.add(t + 11 * us, 1, 4, 'S', 100, "TEST", 100'600); // the quotes are in by now, the pull is not
        h.run();
        CHECK(!h.st().bid.live);  // a bid at 10.00 would have bought from order 3
        CHECK(h.st().ask.live);   // no bid to take: the ask rests at 10.05
        CHECK_EQ(h.st().ask.price, 100'500u);
        CHECK(h.st().fills.empty());
    }
    {
        Harness h(config());
        std::uint64_t t = kOpen;
        h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
        h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);
        h.w.remove(t + 2 * us, 1, 2);                           // no asks: pull both, in at 12 us
        h.w.add(t + 3 * us, 1, 3, 'B', 100, "TEST", 100'500);  // a buyer at our ask's price
        h.w.add(t + 11 * us, 1, 4, 'B', 100, "TEST", 99'900);
        h.run();
        CHECK(!h.st().ask.live);  // an ask at 10.05 would have sold to order 3
        CHECK(h.st().bid.live);
        CHECK_EQ(h.st().bid.price, 100'000u);
        CHECK(h.st().fills.empty());
    }
}

TEST(backtest_stops_adding_at_the_inventory_limit) {
    MmConfig c = config();
    c.max_inventory = 200;
    Harness h(c);
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'S', 100, "TEST", 100'500);
    std::uint64_t ref = 10;
    for (int round = 0; round < 6; ++round) {  // buyers keep getting hit at the bid
        t += 1'000 * us;
        h.w.add(t, 1, ++ref, 'B', 100, "TEST", 100'000);
        h.run();
        t += 1'000 * us;
        h.w.add(t, 1, ++ref, 'B', 100, "TEST", 100'000);  // behind us
        h.w.executed(t + 1, 1, ref - 1, 100, static_cast<std::uint64_t>(round) * 2 + 1);
        h.w.executed(t + 2, 1, ref, 100, static_cast<std::uint64_t>(round) * 2 + 2);
        h.run();
    }
    CHECK_EQ(h.st().inventory, 200);
    CHECK_EQ(h.st().max_abs_inventory, 200);
}

// The limit holds on the short side too: sellers keep lifting our ask, and once
// one more lot would take us below -max_inventory the ask is no longer quoted.
TEST(backtest_stops_selling_at_the_short_inventory_limit) {
    MmConfig c = config();
    c.max_inventory = 200;
    Harness h(c);
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    std::uint64_t ref = 10;
    for (int round = 0; round < 6; ++round) {  // buyers keep lifting the ask
        t += 1'000 * us;
        h.w.add(t, 1, ++ref, 'S', 100, "TEST", 100'500);
        h.run();
        t += 1'000 * us;
        h.w.add(t, 1, ++ref, 'S', 100, "TEST", 100'500);  // behind us
        h.w.executed(t + 1, 1, ref - 1, 100, static_cast<std::uint64_t>(round) * 2 + 1);
        h.w.executed(t + 2, 1, ref, 100, static_cast<std::uint64_t>(round) * 2 + 2);
        h.run();
    }
    CHECK_EQ(h.st().inventory, -200);
    CHECK_EQ(h.st().max_abs_inventory, 200);
    CHECK_EQ(h.st().fills.size(), 2u);
}

// The limit holds while a quote is being moved. The bid at 10.00 is live when the
// touch drops to 9.99, and a sweep through 10.00 then fills it: 100 shares, the
// whole limit. A move to 9.99 used to be sent first (in at 300 us), so it landed
// after the fill and the next sweep filled it too, 200 shares long at a limit of
// 100. Counting what the live quote can still fill, the bid is pulled instead of
// moved, so nothing more can be bought. The second case moves a bid that is
// still on its way, which can land and fill a whole lot just the same.
TEST(backtest_a_quote_filled_while_being_moved_does_not_pass_the_limit) {
    {
        MmConfig c = config();
        c.max_inventory = 100;
        c.latency_ns = 100 * us;
        Harness h(c);
        std::uint64_t t = kOpen;
        h.w.add(t, 1, 1, 'S', 100, "TEST", 100'500);
        h.w.add(t + 1, 1, 2, 'B', 100, "TEST", 100'000);  // we bid 10.00, live at 100 us, behind order 2
        h.w.add(t + 2, 1, 3, 'B', 100, "TEST", 99'900);
        h.w.add(t + 3, 1, 4, 'B', 100, "TEST", 99'800);
        h.run();
        h.w.executed(t + 200 * us, 1, 2, 100, 1);  // 10.00 is down to our bid: the touch is 9.99
        h.run();
        CHECK(h.st().bid.live);
        CHECK_EQ(h.st().bid.price, 100'000u);
        CHECK(h.st().bid.pending());
        CHECK_EQ(h.st().bid.target(), 0u);         // a move could fill a lot on top of the live one: pulled instead

        h.w.executed(t + 210 * us, 1, 3, 50, 2);   // a sweep through 10.00 fills our bid: at the limit
        h.w.executed(t + 305 * us, 1, 3, 50, 3);
        h.w.executed(t + 306 * us, 1, 4, 10, 4);   // and another through 9.99
        h.run();
        CHECK_EQ(h.st().inventory, 100);
        CHECK_EQ(h.st().max_abs_inventory, 100);
        CHECK_EQ(h.st().fills.size(), 1u);
    }
    {
        MmConfig c = config();
        c.max_inventory = 100;
        c.latency_ns = 100 * us;
        Harness h(c);
        std::uint64_t t = kOpen;
        h.w.add(t, 1, 1, 'S', 100, "TEST", 100'500);
        h.w.add(t + 1, 1, 2, 'B', 100, "TEST", 100'000);  // we bid 10.00, in at 100 us
        h.w.add(t + 2, 1, 3, 'B', 100, "TEST", 99'900);
        h.w.add(t + 3, 1, 4, 'B', 100, "TEST", 99'800);
        h.w.remove(t + 10 * us, 1, 2);                     // the touch drops to 9.99 before our bid is in
        h.run();
        CHECK(!h.st().bid.live);
        CHECK_EQ(h.st().bid.target(), 0u);                 // the bid on its way could fill a lot: pulled, not moved

        h.w.executed(t + 105 * us, 1, 3, 50, 1);           // our 10.00 bid is in, and a sweep through it fills it
        h.w.executed(t + 115 * us, 1, 4, 10, 2);           // another sweep, through 9.99
        h.run();
        CHECK_EQ(h.st().inventory, 100);
        CHECK_EQ(h.st().max_abs_inventory, 100);
        CHECK_EQ(h.st().fills.size(), 1u);
    }
}

// The other side of that limit check: a quote that is partly filled can only
// fill what it has left, so that, not a whole lot, is what counts against the
// limit when it is moved. At a limit of 200 the bid has bought 50 of its 100
// shares when a better bid appears. Its last 50 plus a moved lot of 100 can take
// us to 200 at most, so it is moved. Every other test of the check had a whole
// lot still live or one far from the limit, so counting the live quote as a full
// lot passed them all and pulled this bid instead, leaving it out of the book
// with room for a lot.
TEST(backtest_a_partly_filled_quote_counts_only_what_is_left_when_moved) {
    MmConfig c = config();
    c.max_inventory = 200;
    Harness h(c);  // 10 us latency
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);           // two sided: we decide to quote
    h.w.add(t + 100 * us, 1, 3, 'B', 100, "TEST", 100'000);    // quotes live by now; order 3 is behind us
    h.w.remove(t + 200 * us, 1, 1);                            // we are at the front
    h.w.executed(t + 210 * us, 1, 3, 50, 1);                   // it would have hit us: we buy 50
    h.run();
    CHECK_EQ(h.st().inventory, 50);
    CHECK(h.st().bid.live);
    CHECK_EQ(h.st().bid.remaining, 50u);

    h.w.add(t + 300 * us, 1, 4, 'B', 100, "TEST", 100'100);    // a better bid: 50 + 50 + 100 fits in 200
    h.run();
    CHECK(h.st().bid.pending());
    CHECK_EQ(h.st().bid.target(), 100'100u);

    h.w.add(t + 400 * us, 1, 5, 'S', 100, "TEST", 100'600);    // the move is in
    h.run();
    CHECK(h.st().bid.live);
    CHECK_EQ(h.st().bid.price, 100'100u);
    CHECK_EQ(h.st().bid.remaining, 100u);
    CHECK_EQ(h.st().bid.ahead, 100u);
    CHECK_EQ(h.st().inventory, 50);
    CHECK_EQ(h.st().max_abs_inventory, 50);
}

// A pull on its way can fill nothing, so it does not count against the limit when
// the quote is sent again: at a limit of 200 the live bid (100) and a new lot (100)
// fit. The ask goes and comes back within the latency, so the bid is pulled and
// sent again before the pull lands, and both land before a sweep through 10.00.
// No test had a pull still on its way when a side was quoted again, so counting
// it as a lot passed them all and kept the bid out until the pull had landed:
// the sweep missed it.
TEST(backtest_a_pull_on_its_way_does_not_count_toward_the_limit) {
    MmConfig c = config();
    c.max_inventory = 200;
    c.latency_ns = 100 * us;
    Harness h(c);
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);           // two sided: we decide to quote
    h.w.add(t + 150 * us, 1, 3, 'B', 100, "TEST", 99'900);     // quotes live by now
    h.w.remove(t + 200 * us, 1, 2);                            // no ask: both quotes pulled
    h.w.add(t + 210 * us, 1, 4, 'S', 100, "TEST", 100'500);    // the ask is back before the pulls land
    h.run();
    CHECK(h.st().bid.live);
    CHECK_EQ(h.st().bid.sent.size(), 2u);
    CHECK_EQ(h.st().bid.target(), 100'000u);                   // 0 + 100 live + 100 new fits in 200

    h.w.executed(t + 320 * us, 1, 1, 100, 1);                  // pull and new bid are in: we are behind order 1
    h.w.executed(t + 330 * us, 1, 3, 10, 2);                   // a sweep through 10.00 fills us
    h.run();
    CHECK_EQ(h.st().inventory, 100);
    CHECK_EQ(h.st().fills.size(), 1u);
}

// The P&L columns mm_backtest prints. Every other test runs with no rebate, so
// the rebate and net pnl columns were never checked. One lot bought at 10.00 and
// sold at 10.05 earns the 5 cent spread on 100 shares, $5.00, plus the rebate on
// both fills, 200 shares at $0.0020, $0.40, and leaves no inventory to mark.
TEST(backtest_round_trip_pnl_is_the_spread_plus_the_rebate_on_every_share) {
    MmConfig c = config();
    c.rebate_per_share = 0.0020;
    Harness h(c);
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 500, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'B', 300, "TEST", 99'900);
    h.w.add(t + 2, 1, 3, 'S', 500, "TEST", 100'500);
    h.w.add(t + 3, 1, 4, 'S', 300, "TEST", 100'600);
    h.run();
    h.w.executed(t + 100 * us, 1, 1, 500, 1);  // the bid level goes and the next one trades: we buy 100 at 10.00
    h.w.executed(t + 101 * us, 1, 2, 10, 2);
    h.w.executed(t + 200 * us, 1, 3, 500, 3);  // the ask level goes and the next one up trades: we sell 100 at 10.05
    h.w.executed(t + 201 * us, 1, 4, 10, 4);
    h.run();
    CHECK_EQ(h.st().inventory, 0);
    CHECK_EQ(h.st().fills.size(), 2u);
    const auto s = h.b.observer().summary(h.st());
    CHECK_EQ(s.fills, 2u);
    CHECK_EQ(s.shares, 200u);
    CHECK(std::fabs(s.spread_pnl - 5.0) < 1e-9);
    CHECK(std::fabs(s.rebates - 0.40) < 1e-9);
    CHECK(std::fabs(s.net_pnl - 5.40) < 1e-9);
}

// Open inventory is marked at the mid, which is half a price unit when bid + ask
// is odd, as it is for a sub dollar stock quoted in hundredths of a cent. We buy
// 100 at 0.5001 with the ask at 0.5004: marked at 0.50025 the position is worth
// $0.015 more than it cost. Halving bid + ask as an integer marked it at 0.5002.
TEST(backtest_open_inventory_is_marked_at_the_exact_mid) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 5'001);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 5'004);
    h.w.add(t + 50 * us, 1, 3, 'B', 100, "TEST", 5'001);  // behind us
    h.run();
    CHECK(h.st().bid.live);
    h.w.executed(t + 100 * us, 1, 1, 100, 1);
    h.w.executed(t + 101 * us, 1, 3, 100, 2);  // reaches the order behind us: we bought 100 at 0.5001
    h.run();
    CHECK_EQ(h.st().inventory, 100);
    CHECK_EQ(h.st().last_mid2, 10'005u);
    const auto s = h.b.observer().summary(h.st());
    CHECK(std::fabs(s.spread_pnl - 0.015) < 1e-9);
    CHECK(std::fabs(s.net_pnl - 0.015) < 1e-9);
}

// A sale is adverse when the price then rises: we sold 100 at 10.02 and the mid
// moves to 10.06, so the markout is 4 cents a share against us, and the short
// position marked at that mid shows the same $4 loss.
TEST(backtest_markout_of_a_sale_measures_adverse_selection) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'S', 100, "TEST", 100'200);
    h.w.add(t + 1, 1, 2, 'B', 100, "TEST", 100'000);
    h.w.add(t + 50 * us, 1, 3, 'S', 100, "TEST", 100'200);  // behind us
    h.run();
    h.w.executed(t + 100 * us, 1, 1, 100, 1);
    h.w.executed(t + 101 * us, 1, 3, 100, 2);  // we sold 100 at 10.0200
    // the market rises: the ask moves to 10.07, the bid to 10.05
    h.w.add(t + 200 * us, 1, 4, 'S', 100, "TEST", 100'700);
    h.w.remove(t + 300 * us, 1, 2);
    h.w.add(t + 301 * us, 1, 5, 'B', 100, "TEST", 100'500);
    h.w.add(t + 2'000'000 * us, 1, 6, 'B', 100, "TEST", 100'400);  // 2 s later, to trigger the 1 s mark
    h.run();
    CHECK_EQ(h.st().inventory, -100);
    CHECK_EQ(h.st().fills.size(), 1u);
    if (!h.st().fills.empty()) {
        const auto& f = h.st().fills[0];
        CHECK_EQ(f.side, 'S');
        CHECK(f.marked >= 2);
        CHECK(std::fabs(f.markout[1] - (-0.04)) < 1e-9);  // mid 10.06 vs 10.02: lost 4 cents a share
    }
    const auto s = h.b.observer().summary(h.st());
    CHECK(std::fabs(s.spread_pnl - (-4.0)) < 1e-9);  // short 100 marked 4 cents above the sale
    CHECK(std::fabs(s.markout[1] - (-0.04)) < 1e-9);
}

// Before start_ns (09:30) the strategy does not quote, however two sided the
// pre-market book is, and a pre-market mid is not one it marks with. Every other
// test starts at the open, so quoting from the first two sided book of the day
// (Nasdaq's pre-market opens at 04:00) passed them all: here it bought 30 shares
// a minute before the open from an order that arrived behind it.
TEST(backtest_does_not_quote_before_the_start_time) {
    Harness h(config());
    std::uint64_t t = kOpen - 60'000'000 * us;  // 09:29:00
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);           // two sided, but before the open
    h.w.add(t + 100 * us, 1, 3, 'B', 100, "TEST", 100'000);
    h.w.executed(t + 200 * us, 1, 1, 100, 1);
    h.w.executed(t + 201 * us, 1, 3, 30, 2);                  // would have reached a bid behind order 1
    h.run();
    CHECK(!h.st().bid.live);
    CHECK(!h.st().bid.pending());
    CHECK(!h.st().ask.live);
    CHECK(!h.st().ask.pending());
    CHECK_EQ(h.st().quote_updates, 0u);
    CHECK(h.st().fills.empty());
    CHECK_EQ(h.st().inventory, 0);
    CHECK_EQ(h.st().last_mid2, 0u);

    h.w.add(kOpen, 1, 4, 'S', 100, "TEST", 100'600);           // the first message from the open on: quote
    h.run();
    CHECK(h.st().bid.pending());
    CHECK_EQ(h.st().bid.target(), 100'000u);
    CHECK(h.st().ask.pending());
    CHECK_EQ(h.st().ask.target(), 100'500u);
    CHECK_EQ(h.st().last_mid2, std::uint64_t{100'000 + 100'500});
}

// At stop_ns the strategy pulls its quotes, so nothing after the stop can fill
// it, and the mid used to mark the inventory is the last one seen before the stop.
TEST(backtest_pulls_quotes_at_the_stop_time) {
    MmConfig c = config();
    c.stop_ns = kOpen + 1'000'000 * us;  // one second of trading
    Harness h(c);
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);
    h.w.add(t + 100 * us, 1, 3, 'B', 100, "TEST", 100'000);  // behind us
    h.run();
    CHECK(h.st().bid.live);
    CHECK(h.st().ask.live);

    const std::uint64_t stop = c.stop_ns;
    h.w.add(stop + 1 * us, 1, 4, 'S', 100, "TEST", 100'400);  // the touch moves after the stop
    h.w.remove(stop + 100 * us, 1, 1);                        // the order ahead of us goes...
    h.w.executed(stop + 101 * us, 1, 3, 30, 1);               // ...and one behind us trades
    h.run();
    CHECK(!h.st().bid.live);
    CHECK(!h.st().ask.live);
    CHECK_EQ(h.st().inventory, 0);
    CHECK(h.st().fills.empty());
    CHECK_EQ(h.st().last_mid2, std::uint64_t{100'000 + 100'500});  // not the 10.04 ask seen after the stop
}

// A locked book (bid at the ask) has no spread to quote and no mid to mark with.
// The feed can show one, for instance while a halted stock collects orders it
// does not trade, so the strategy pulls both quotes, keeps the last mid of a two
// sided book for marking the inventory, and leaves a fill unmarked until the
// book is two sided again.
// Every other feed kept the ask above the bid, so an "ask >= bid" in place of
// "ask > bid" passed them all: it moved the bid onto the ask, marked the 100 ms
// markout at the locked price and marked the inventory there too.
TEST(backtest_a_locked_book_is_not_quoted_or_marked) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);          // two sided: quote 10.00 / 10.05
    h.w.add(t + 50 * us, 1, 3, 'B', 100, "TEST", 100'000);    // behind us
    h.w.executed(t + 100 * us, 1, 1, 100, 1);                 // nothing ahead of us now
    h.w.executed(t + 101 * us, 1, 3, 60, 2);                  // we buy 60 at 10.00
    h.run();
    CHECK_EQ(h.st().inventory, 60);
    CHECK_EQ(h.st().last_mid2, std::uint64_t{100'000 + 100'500});
    const std::uint64_t updates = h.st().quote_updates;

    h.w.add(t + 200 * us, 1, 4, 'B', 100, "TEST", 100'500);   // a bid at the ask: the book is locked
    h.run();
    CHECK(h.st().bid.pending());
    CHECK_EQ(h.st().bid.target(), 0u);                        // both quotes are pulled
    CHECK(h.st().ask.pending());
    CHECK_EQ(h.st().ask.target(), 0u);
    CHECK_EQ(h.st().quote_updates, updates + 2);
    CHECK_EQ(h.st().last_mid2, std::uint64_t{100'000 + 100'500});  // not 10.05, the locked price

    h.w.add(t + 200'000 * us, 1, 5, 'S', 100, "TEST", 100'600);    // 100 ms after the fill, still locked
    h.run();
    CHECK(!h.st().bid.live);
    CHECK(!h.st().ask.live);
    CHECK_EQ(h.st().fills.at(0).marked, 0);                   // no mid to mark the fill with yet

    h.w.remove(t + 300'000 * us, 1, 4);                       // two sided again: 10.00 / 10.05
    h.w.add(t + 400'000 * us, 1, 6, 'B', 100, "TEST", 99'900);
    h.run();
    const auto& f = h.st().fills.at(0);
    CHECK_EQ(f.marked, 1);
    CHECK(std::fabs(f.markout[0] - 0.025) < 1e-9);            // mid 10.025 against the 10.00 we paid
    CHECK(h.st().bid.live);                                   // and quoting again
    CHECK_EQ(h.st().bid.price, 100'000u);
    const auto s = h.b.observer().summary(h.st());
    CHECK(std::fabs(s.spread_pnl - 60 * 0.025) < 1e-9);       // 60 shares marked at that mid
}

TEST(backtest_markout_measures_adverse_selection) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'200);
    h.w.add(t + 50 * us, 1, 3, 'B', 100, "TEST", 100'000);
    h.run();
    h.w.executed(t + 100 * us, 1, 1, 100, 1);
    h.w.executed(t + 101 * us, 1, 3, 100, 2);  // we bought 100 at 10.0000
    // the market drops: the bid moves to 9.95, the ask to 9.97
    h.w.add(t + 200 * us, 1, 4, 'B', 100, "TEST", 99'500);
    h.w.remove(t + 300 * us, 1, 2);
    h.w.add(t + 301 * us, 1, 5, 'S', 100, "TEST", 99'700);
    h.w.add(t + 2'000'000 * us, 1, 6, 'B', 100, "TEST", 99'400);  // 2 s later, to trigger the 1 s mark
    h.run();
    const auto& f = h.st().fills.at(0);
    CHECK(f.marked >= 2);
    CHECK(std::fabs(f.markout[1] - (-0.04)) < 1e-9);  // mid 9.96 vs 10.00: lost 4 cents a share
}

// The markouts mm_backtest prints are per share: each fill weighs by its size,
// and a fill counts at a horizon only once that horizon has passed. Every test
// above has one fill, so an average over fills instead of shares, or one that
// counted a fill not yet marked as a markout of 0, passed them all. Here 60
// shares mark 0 and then 40 shares mark +0.5 cents at 100 ms, so the average is
// +0.2 cents, not +0.25; and at 1 s only the 60 share fill has been marked.
TEST(backtest_markout_average_is_per_share_over_the_fills_marked_so_far) {
    Harness h(config());
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'200);
    h.w.add(t + 50 * us, 1, 3, 'B', 100, "TEST", 100'000);  // behind us
    h.w.executed(t + 100 * us, 1, 1, 100, 1);                // nothing ahead now
    h.w.executed(t + 101 * us, 1, 3, 60, 2);                 // we buy 60 at 10.00
    h.w.executed(t + 50'101 * us, 1, 3, 40, 3);              // 50 ms later, the other 40
    h.w.add(t + 60'000 * us, 1, 4, 'B', 100, "TEST", 99'800);     // mid 10.00
    h.w.add(t + 100'200 * us, 1, 5, 'S', 100, "TEST", 100'200);   // marks the 60 at 100 ms: 0
    h.w.add(t + 120'000 * us, 1, 6, 'B', 100, "TEST", 99'900);    // mid 10.005
    h.w.add(t + 150'200 * us, 1, 7, 'S', 100, "TEST", 100'200);   // marks the 40 at 100 ms: +0.5 cents
    h.w.add(t + 1'020'000 * us, 1, 8, 'S', 100, "TEST", 100'200); // marks only the 60 at 1 s: +0.5 cents
    h.run();
    const auto& fills = h.st().fills;
    CHECK_EQ(fills.size(), 2u);
    if (fills.size() == 2) {
        CHECK_EQ(fills[0].shares, 60u);
        CHECK_EQ(fills[1].shares, 40u);
        CHECK_EQ(fills[0].marked, 2);
        CHECK_EQ(fills[1].marked, 1);
    }
    const auto s = h.b.observer().summary(h.st());
    CHECK(std::fabs(s.markout[0] - 0.002) < 1e-9);  // (60 x 0 + 40 x 0.005) / 100 shares
    CHECK(std::fabs(s.markout[1] - 0.005) < 1e-9);  // the 60 alone, not (60 x 0.005 + 40 x 0) / 100
    CHECK_EQ(s.markout[2], 0.0);                    // nothing has reached 10 s
}

// Prices are 4 implied decimals in 32 bits, so a stock near $300,000 (Berkshire A
// traded there in 2019) has bid + ask past 2^32. The mid used for markouts and for
// marking the inventory must not be summed in 32 bits.
TEST(backtest_mid_of_a_high_priced_stock_does_not_overflow) {
    Harness h(config());
    std::uint64_t t = kOpen;
    const std::uint32_t bid = 2'999'900'000u, ask = 3'000'100'000u;  // $299,990 and $300,010
    h.w.add(t, 1, 1, 'B', 100, "TEST", bid);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", ask);
    h.w.add(t + 50 * us, 1, 3, 'B', 100, "TEST", bid);  // behind us
    h.run();
    h.w.executed(t + 100 * us, 1, 1, 100, 1);
    h.w.executed(t + 101 * us, 1, 3, 100, 2);  // we bought 100 at $299,990
    h.w.add(t + 200 * us, 1, 5, 'B', 100, "TEST", bid);  // the bid refills, so the mid stays $300,000
    h.w.add(t + 2'000'000 * us, 1, 4, 'S', 100, "TEST", ask + 10'000);  // 2 s later: triggers the 1 s mark
    h.run();
    const auto& f = h.st().fills.at(0);
    CHECK_EQ(f.price, bid);
    CHECK(f.marked >= 2);
    CHECK(std::fabs(f.markout[1] - 10.0) < 1e-6);  // mid $300,000: $10 a share in our favour
    const auto s = h.b.observer().summary(h.st());
    CHECK_EQ(s.inventory, 100);
    CHECK(std::fabs(s.spread_pnl - 1000.0) < 1e-6);  // 100 shares marked $10 above cost
}

// A requested symbol with no order activity used to vanish from the report
// without a word. Both a name the feed never lists and a listed stock that
// never gets an order come back from not_seen(); a quoted stock does not.
TEST(backtest_names_requested_symbols_that_never_traded) {
    Writer w;
    BookBuilder<MarketMaker> b(MarketMaker(config(), {"TEST", "QUIET", "aapl"}));
    w.stock_directory(1, 1, "TEST");
    w.stock_directory(2, 2, "QUIET");
    w.add(kOpen, 1, 1, 'B', 100, "TEST", 100'000);
    Framer::each(w.buffer().data(), w.buffer().size(), [&](const Message& m) { b.on(m); });
    CHECK_EQ(b.observer().states().size(), std::size_t{1});
    CHECK((b.observer().not_seen() == std::vector<std::string>{"QUIET", "aapl"}));
}

// mm_backtest rebuilds every stock on the day but quotes only the --symbols, so on
// a real day thousands of stocks are seen and ignored. Every other test's feed
// had only stocks that were asked for, so a stock not asked for never reached
// the strategy. OTHER mirrors TEST's book and then trades through the price of
// our bid: it gets no row and no quote, and none of it may move our quote, our
// place in the queue or our inventory.
TEST(backtest_a_stock_not_asked_for_is_not_quoted_and_does_not_touch_our_quotes) {
    Harness h(config());  // quotes TEST only
    h.w.stock_directory(2, 2, "OTHER");
    std::uint64_t t = kOpen;
    h.w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    h.w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);           // two sided: quote 10.00 / 10.05
    h.w.add(t + 2, 2, 11, 'B', 200, "OTHER", 100'000);
    h.w.add(t + 3, 2, 12, 'S', 100, "OTHER", 100'500);
    h.w.add(t + 100 * us, 1, 3, 'S', 100, "TEST", 100'600);    // our quotes are live by now
    h.run();
    CHECK(h.st().bid.live);
    CHECK_EQ(h.st().bid.ahead, 100u);
    const std::uint64_t updates = h.st().quote_updates;

    h.w.executed(t + 200 * us, 2, 11, 200, 1);                 // OTHER's bid at our price goes...
    h.w.add(t + 201 * us, 2, 13, 'B', 100, "OTHER", 99'900);
    h.w.executed(t + 202 * us, 2, 13, 50, 2);                  // ...and the trade goes on below it
    h.w.remove(t + 203 * us, 2, 12);
    h.run();
    CHECK_EQ(h.b.observer().states().size(), std::size_t{1});
    CHECK(h.st().symbol == "TEST");
    CHECK(h.b.observer().not_seen().empty());
    CHECK(h.st().fills.empty());
    CHECK_EQ(h.st().inventory, 0);
    CHECK(h.st().bid.live);
    CHECK(!h.st().bid.pending());
    CHECK_EQ(h.st().bid.ahead, 100u);
    CHECK_EQ(h.st().quote_updates, updates);
}

// A stock is matched to --symbols by the name its directory (R) message gives it.
// Every other feed here listed the stock before its first order, so nothing
// checked what happens to orders that come first: the book has no name yet, and
// if that blank name were looked up in --symbols and found missing, the stock
// would be filed as not asked for and never quoted, even once its R arrived. It
// must stay undecided until the name is known, then be quoted like any other.
TEST(backtest_a_stock_listed_after_its_first_orders_is_still_quoted) {
    Writer w;
    BookBuilder<MarketMaker> b(MarketMaker(config(), {"TEST"}));
    auto run = [&] {
        Framer::each(w.buffer().data(), w.buffer().size(), [&](const Message& m) { b.on(m); });
        w.clear();
    };
    std::uint64_t t = kOpen;
    w.add(t, 1, 1, 'B', 100, "TEST", 100'000);
    w.add(t + 1, 1, 2, 'S', 100, "TEST", 100'500);  // two sided, but the stock has no name yet
    run();
    CHECK(b.observer().states().empty());

    w.stock_directory(t + 2, 1, "TEST");
    w.add(t + 3, 1, 3, 'B', 100, "TEST", 99'900);        // first change after the name is known: quote
    w.add(t + 100 * us, 1, 4, 'S', 100, "TEST", 100'600);  // our quotes are live by now
    run();
    const auto& states = b.observer().states();
    CHECK(states.size() == 1 && states[0].symbol == "TEST");
    CHECK(b.observer().not_seen().empty());
    if (states.size() == 1) {
        CHECK(states[0].bid.live);
        CHECK_EQ(states[0].bid.price, 100'000u);
        CHECK_EQ(states[0].bid.ahead, 100u);
        CHECK(states[0].ask.live);
        CHECK_EQ(states[0].ask.price, 100'500u);
    }
}

// "AAPL, MSFT" used to ask for " MSFT", which no stock is called, so the day was
// replayed and the row was simply missing. Spaces around a name now go, and a
// name that still cannot match a stock is refused before anything is read.
TEST(backtest_symbol_list_drops_spaces_and_refuses_names_that_cannot_match) {
    std::vector<std::string> got;
    CHECK(parse_symbols("AAPL, MSFT ,\tSPY", got).empty());
    CHECK((got == std::vector<std::string>{"AAPL", "MSFT", "SPY"}));
    got.clear();
    CHECK(parse_symbols("QQQ", got).empty());
    CHECK((got == std::vector<std::string>{"QQQ"}));
    for (const char* bad : {"", "A,,B", "A,", ",A", "A, ,B", "A B", "TOOLONGNM"}) {
        got.clear();
        CHECK(!parse_symbols(bad, got).empty());
    }
    got.clear();
    CHECK(parse_symbols("ABCDEFGH", got).empty());  // exactly the 8 the field holds
}

// Nasdaq lists stocks in upper case, so "--symbols aapl,Msft" used to replay the
// whole day and report nothing but "no order activity" for both.
TEST(backtest_symbol_list_reads_lower_case_names_as_the_feed_spells_them) {
    std::vector<std::string> got;
    CHECK(parse_symbols("aapl, Msft,BRK.b", got).empty());
    CHECK((got == std::vector<std::string>{"AAPL", "MSFT", "BRK.B"}));

    Writer w;
    BookBuilder<MarketMaker> b(MarketMaker(config(), got));
    w.stock_directory(1, 1, "AAPL");
    w.add(kOpen, 1, 1, 'B', 100, "AAPL", 100'000);
    Framer::each(w.buffer().data(), w.buffer().size(), [&](const Message& m) { b.on(m); });
    const auto& states = b.observer().states();
    CHECK(states.size() == 1 && states[0].symbol == "AAPL");
    CHECK((b.observer().not_seen() == std::vector<std::string>{"BRK.B", "MSFT"}));
}

// The hand written feeds above pin one rule each. This runs the strategy over a
// whole synthetic day for 20 stocks, at a small and a large latency and with a
// tight inventory limit, and checks what must hold whatever the flow does: the
// inventory stays within the limit on both sides, no quote is ever filled for
// more than one lot (a sweep or a fill from behind is capped at what is left),
// the inventory and cash are exactly the sum of the fills, and replaying the day
// through on_batch, the prefetching path mm_backtest uses, gives the same fills
// as applying one message at a time.
TEST(backtest_synthetic_day_keeps_inventory_and_cash_consistent_with_its_fills) {
    me::itch::SyntheticSession session(20, 5);
    std::vector<std::uint8_t> bytes;
    write_synthetic_day(session, 200'000, [&](const std::uint8_t* p, std::size_t k) { bytes.insert(bytes.end(), p, p + k); });
    std::vector<Message> msgs;
    Framer::each(bytes.data(), bytes.size(), [&](const Message& m) { msgs.push_back(m); });

    std::vector<std::string> symbols;
    for (int s = 0; s < 20; ++s) symbols.push_back("SYM" + std::to_string(s));

    std::uint64_t total_fills = 0;
    for (std::uint64_t latency : {std::uint64_t{0}, 50 * us, 20'000 * us}) {
        MmConfig cfg = config();
        cfg.max_inventory = 300;
        cfg.latency_ns = latency;
        BookBuilder<MarketMaker> one(MarketMaker(cfg, symbols));
        for (const Message& m : msgs) one.on(m);
        BookBuilder<MarketMaker> batched(MarketMaker(cfg, symbols));
        for (std::size_t i = 0; i < msgs.size(); i += 777) batched.on_batch(msgs.data() + i, std::min<std::size_t>(777, msgs.size() - i));

        const auto& states = one.observer().states();
        const auto& other = batched.observer().states();
        CHECK_EQ(states.size(), other.size());
        for (std::size_t k = 0; k < states.size() && k < other.size(); ++k) {
            const MarketMaker::State& s = states[k];
            std::int64_t inventory = 0, cash = 0, peak = 0;
            bool lots_ok = true;
            for (const Fill& f : s.fills) {
                lots_ok = lots_ok && f.shares > 0 && f.shares <= cfg.lot;
                const std::int64_t signed_shares = f.side == 'B' ? f.shares : -static_cast<std::int64_t>(f.shares);
                inventory += signed_shares;
                cash -= signed_shares * static_cast<std::int64_t>(f.price);
                peak = std::max<std::int64_t>(peak, inventory < 0 ? -inventory : inventory);
            }
            CHECK(lots_ok);
            CHECK_EQ(s.inventory, inventory);
            CHECK_EQ(s.cash, cash);
            CHECK_EQ(s.max_abs_inventory, peak);
            CHECK(peak <= cfg.max_inventory);

            const MarketMaker::State& b = other[k];
            bool same = b.symbol == s.symbol && b.fills.size() == s.fills.size() && b.cash == s.cash &&
                        b.inventory == s.inventory && b.quote_updates == s.quote_updates;
            for (std::size_t i = 0; same && i < s.fills.size(); ++i)
                same = b.fills[i].ts == s.fills[i].ts && b.fills[i].side == s.fills[i].side &&
                       b.fills[i].price == s.fills[i].price && b.fills[i].shares == s.fills[i].shares;
            CHECK(same);
            total_fills += s.fills.size();
        }
    }
    CHECK(total_fills > 100);  // the day must actually trade against the quotes, or none of this says anything
}
