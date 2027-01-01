// ITCH 5.0: message framing and fields, hand written scenarios, and a
// differential test where the matching engine is the ground truth. Many
// engines (one per stock) produce an interleaved ITCH feed; the book builder,
// seeing only that feed, must reconstruct every engine's book exactly: the
// same price levels, the same quantities, the same order counts, and the same
// queue order within each level.
#include <cstdio>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "check.hpp"
#include "me/itch/book_builder.hpp"
#include "me/itch/engine_feed.hpp"
#include "me/itch/messages.hpp"
#include "me/itch/writer.hpp"

using namespace me;
using namespace me::itch;

namespace {

std::vector<Message> parse_all(const std::vector<std::uint8_t>& buf) {
    std::vector<Message> out;
    std::size_t used = Framer::each(buf.data(), buf.size(), [&](const Message& m) { out.push_back(m); });
    CHECK_EQ(used, buf.size());
    return out;
}

void feed(BookBuilder<>& b, Writer& w) {
    Framer::each(w.buffer().data(), w.buffer().size(), [&](const Message& m) { b.on(m); });
    w.clear();
}

// Every level on both sides, and the queue at the top few levels.
bool same_book(SyntheticSession::Book& engine, BookBuilder<>& builder, std::uint16_t locate, int queue_levels,
               std::string* why) {
    StockBook& got = builder.book(locate);
    for (Side s : {Side::Buy, Side::Sell}) {
        const char side = s == Side::Buy ? 'B' : 'S';
        auto want = engine.depth(s, 1'000'000);
        const LevelSide& have = got.side(side);
        if (have.size() != want.size()) {
            *why = std::string("level count on ") + side + ": " + std::to_string(have.size()) + " vs " +
                   std::to_string(want.size());
            return false;
        }
        for (std::size_t i = 0; i < want.size(); ++i) {
            const PxLevel& lv = have.at(i);
            if (lv.price != EngineToItch::px(want[i].price) || lv.total != static_cast<std::uint64_t>(want[i].qty) ||
                lv.count != want[i].orders) {
                *why = std::string("level ") + std::to_string(i) + " on " + side + " differs";
                return false;
            }
            if (static_cast<int>(i) < queue_levels) {
                auto ids = engine.queue_at(s, want[i].price);
                auto refs = builder.queue(locate, side, lv.price);
                if (ids.size() != refs.size()) {
                    *why = "queue length differs";
                    return false;
                }
                for (std::size_t k = 0; k < ids.size(); ++k)
                    if (engine.listener().ref_of(ids[k]) != refs[k]) {
                        *why = "queue order differs at level " + std::to_string(i);
                        return false;
                    }
            }
        }
    }
    return true;
}

}  // namespace

TEST(itch_round_trips_every_message_type_we_write) {
    Writer w;
    w.system_event(1, 'O');
    w.stock_directory(2, 7, "AAPL");
    w.add(3, 7, 1001, 'B', 300, "AAPL", 1'234'500);
    w.add(4, 7, 1002, 'S', 200, "AAPL", 1'235'000, true);
    w.executed(5, 7, 1001, 100, 9);
    w.executed_with_price(6, 7, 1002, 50, 10, 1'234'900);
    w.cancel(7, 7, 1001, 20);
    w.replace(8, 7, 1002, 1003, 400, 1'236'000);
    w.remove(9, 7, 1001);
    w.hidden_trade(10, 7, 'S', 77, "AAPL", 1'234'700, 11);
    auto msgs = parse_all(w.buffer());
    CHECK_EQ(msgs.size(), 10u);
    CHECK(msgs[1].directory_stock() == "AAPL    ");
    CHECK_EQ(msgs[2].add_ref(), 1001u);
    CHECK(msgs[2].add_side() == 'B');
    CHECK_EQ(msgs[2].add_shares(), 300u);
    CHECK_EQ(msgs[2].add_price(), 1'234'500u);
    CHECK_EQ(msgs[2].locate(), 7);
    CHECK_EQ(msgs[2].timestamp(), 3u);
    CHECK(msgs[3].type() == 'F');
    CHECK_EQ(msgs[4].exec_shares(), 100u);
    CHECK_EQ(msgs[4].match_number(), 9u);
    CHECK_EQ(msgs[5].exec_price(), 1'234'900u);
    CHECK_EQ(msgs[6].cancel_shares(), 20u);
    CHECK_EQ(msgs[7].replace_old(), 1002u);
    CHECK_EQ(msgs[7].replace_new(), 1003u);
    CHECK_EQ(msgs[7].replace_shares(), 400u);
    CHECK_EQ(msgs[7].replace_price(), 1'236'000u);
    CHECK_EQ(msgs[9].trade_shares(), 77u);

    // Every field each message carries, not only the ones above. The differential test catches a writer
    // slip only where the builder reads the field and the engine's book disagrees, so a P's side, price
    // and stock (only an observer sees them), the system event code, the C printable flag, the F
    // attribution and the match numbers had nothing checking them at all.
    const char types[] = {'S', 'R', 'A', 'F', 'E', 'C', 'X', 'U', 'D', 'P'};
    for (std::size_t i = 0; i < msgs.size(); ++i) {
        CHECK(msgs[i].type() == types[i]);
        CHECK_EQ(msgs[i].len, kLength[static_cast<std::uint8_t>(types[i])]);
        CHECK_EQ(msgs[i].locate(), i == 0 ? 0 : 7);
        CHECK_EQ(msgs[i].timestamp(), i + 1);
    }
    CHECK(msgs[0].event_code() == 'O');
    CHECK(msgs[2].add_stock() == "AAPL    ");
    CHECK_EQ(msgs[3].add_ref(), 1002u);
    CHECK(msgs[3].add_side() == 'S');
    CHECK_EQ(msgs[3].add_shares(), 200u);
    CHECK(msgs[3].add_stock() == "AAPL    ");
    CHECK_EQ(msgs[3].add_price(), 1'235'000u);
    CHECK(std::string(reinterpret_cast<const char*>(msgs[3].p + 36), 4) == "MPID");
    CHECK_EQ(msgs[4].ref(), 1001u);
    CHECK_EQ(msgs[5].ref(), 1002u);
    CHECK_EQ(msgs[5].exec_shares(), 50u);
    CHECK_EQ(msgs[5].match_number(), 10u);
    CHECK(msgs[5].printable() == 'Y');
    CHECK_EQ(msgs[6].ref(), 1001u);
    CHECK_EQ(msgs[8].ref(), 1001u);
    CHECK(msgs[9].add_side() == 'S');
    CHECK(msgs[9].add_stock() == "AAPL    ");
    CHECK_EQ(msgs[9].trade_price(), 1'234'700u);
    CHECK_EQ(be64(msgs[9].p + 36), 11u);  // match number
}

TEST(itch_framer_handles_any_split) {
    Writer w;
    for (int i = 0; i < 50; ++i) w.add(static_cast<std::uint64_t>(i), 1, 100 + static_cast<std::uint64_t>(i), 'B', 100, "X", 10'000);
    const auto& all = w.buffer();
    for (std::size_t cut = 0; cut <= all.size(); cut += 7) {  // feed in two arbitrary pieces
        std::vector<std::uint8_t> carry(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(cut));
        int n = 0;
        std::size_t used = Framer::each(carry.data(), carry.size(), [&](const Message&) { ++n; });
        carry.erase(carry.begin(), carry.begin() + static_cast<std::ptrdiff_t>(used));
        carry.insert(carry.end(), all.begin() + static_cast<std::ptrdiff_t>(cut), all.end());
        Framer::each(carry.data(), carry.size(), [&](const Message&) { ++n; });
        CHECK_EQ(n, 50);
    }
}

TEST(itch_rejects_wrong_length_for_type) {
    std::vector<std::uint8_t> bad = {0, 5, 'A', 0, 1, 0, 0};
    bool threw = false;
    try {
        Framer::each(bad.data(), bad.size(), [](const Message&) {});
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
}

// Every message type in the ITCH 5.0 specification, at the length the specification gives it,
// written out here rather than read from kLength. The writer only produces S, R, A, F, E, C, X, D,
// U and P, so a wrong entry for any other type passed every test, yet the framer throws on the
// first such message of a real day (every day has NOII and cross messages), ending the
// replay. Each type must frame at its length and be refused one byte either side of it.
TEST(itch_framer_takes_every_spec_message_type_at_its_spec_length) {
    const std::vector<std::pair<char, std::uint16_t>> spec = {
        {'S', 12}, {'R', 39}, {'H', 25}, {'Y', 20}, {'L', 26}, {'V', 35}, {'W', 12}, {'K', 28},
        {'J', 35}, {'h', 21}, {'A', 36}, {'F', 40}, {'E', 31}, {'C', 36}, {'X', 23}, {'D', 19},
        {'U', 35}, {'P', 44}, {'Q', 40}, {'B', 19}, {'I', 50}, {'N', 20}, {'O', 48}};
    auto message = [](char type, std::uint16_t len) {
        std::vector<std::uint8_t> m(2 + len, 0);
        put16(m.data(), len);
        m[2] = static_cast<std::uint8_t>(type);
        put48(m.data() + 2 + 5, 77);  // timestamp
        return m;
    };
    for (auto [type, len] : spec) {
        const auto m = message(type, len);
        int n = 0;
        std::uint64_t ts = 0;
        std::size_t used = 0;
        try {
            used = Framer::each(m.data(), m.size(), [&](const Message& msg) { ++n, ts = msg.timestamp(); });
        } catch (const std::runtime_error&) {
            std::printf("  type %c refused at its spec length %u\n", type, static_cast<unsigned>(len));
        }
        CHECK_EQ(used, m.size());
        CHECK_EQ(n, 1);
        CHECK_EQ(ts, 77u);
        for (std::uint16_t off : {static_cast<std::uint16_t>(len - 1), static_cast<std::uint16_t>(len + 1)}) {
            const auto bad = message(type, off);
            bool threw = false;
            try {
                Framer::each(bad.data(), bad.size(), [](const Message&) {});
            } catch (const std::runtime_error&) {
                threw = true;
            }
            if (!threw) std::printf("  type %c taken at %u bytes\n", type, static_cast<unsigned>(off));
            CHECK(threw);
        }
    }
}

TEST(itch_rejects_a_message_shorter_than_the_common_header) {
    // Every ITCH 5.0 message starts with type, locate, tracking number and timestamp: 11 bytes. A type the
    // table does not know is passed through for forward compatibility, but not one too short to hold that
    // header, since every consumer may read its timestamp (itch_replay --parse-only does, for each message).
    for (std::uint8_t len : {1, 5, 10}) {
        std::vector<std::uint8_t> bad = {0, len, 'Z'};
        bad.resize(2 + len, 0);
        bool threw = false;
        try {
            Framer::each(bad.data(), bad.size(), [](const Message&) {});
        } catch (const std::runtime_error&) {
            threw = true;
        }
        CHECK(threw);
    }
    std::vector<std::uint8_t> high = {0, 3, 0xC8, 0, 1};  // a type byte past ASCII, too short as well
    bool threw = false;
    try {
        Framer::each(high.data(), high.size(), [](const Message&) {});
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
    // An unknown type with at least the header is still passed on, timestamp intact.
    std::vector<std::uint8_t> future = {0, 11, 'Z', 0, 1, 0, 2, 0, 0, 0, 0, 0, 42};
    int n = 0;
    std::uint64_t ts = 0;
    CHECK_EQ(Framer::each(future.data(), future.size(), [&](const Message& m) { ++n; ts = m.timestamp(); }),
             future.size());
    CHECK_EQ(n, 1);
    CHECK_EQ(ts, 42u);
}

TEST(itch_builder_applies_partial_cancel_execute_replace_delete) {
    Writer w;
    BookBuilder<> b;
    w.stock_directory(1, 3, "MSFT");
    w.add(2, 3, 1, 'B', 500, "MSFT", 4'000'000);
    w.add(3, 3, 2, 'B', 300, "MSFT", 4'000'000);
    w.add(4, 3, 3, 'B', 100, "MSFT", 3'999'900);
    w.add(5, 3, 4, 'S', 200, "MSFT", 4'000'100);
    feed(b, w);
    StockBook& s = b.book(3);
    CHECK(s.name() == "MSFT");
    CHECK_EQ(s.best_bid(), 4'000'000u);
    CHECK_EQ(s.bids.best().total, 800u);
    CHECK_EQ(s.bids.size(), 2u);
    CHECK_EQ(s.messages, 4u);  // the directory is not an order message

    w.executed(6, 3, 1, 500, 1);  // the first order at the touch is filled completely
    w.cancel(7, 3, 2, 100);       // the second keeps its place with 200 left
    feed(b, w);
    CHECK_EQ(s.bids.best().total, 200u);
    CHECK((b.queue(3, 'B', 4'000'000) == std::vector<std::uint64_t>{2}));

    w.replace(8, 3, 3, 30, 150, 4'000'000);  // moves up and joins the back of the queue
    feed(b, w);
    CHECK_EQ(s.bids.size(), 1u);
    CHECK((b.queue(3, 'B', 4'000'000) == std::vector<std::uint64_t>{2, 30}));
    CHECK_EQ(s.bids.best().total, 350u);
    CHECK_EQ(s.messages, 7u);  // a U is one message, though it removes one order and adds another

    w.remove(9, 3, 4);
    feed(b, w);
    CHECK(s.asks.empty());
    CHECK_EQ(s.messages, 8u);
    CHECK_EQ(b.stats().unknown_ref, 0u);
    CHECK_EQ(b.live_orders(), 2u);
}

// queue() is a query, so it must not change the builder. It used to go through
// book(), which grows the book vector up to the locate asked for: asking about a
// stock with no messages added empty books, and the resize moved every existing
// book, so a StockBook& the caller held (as tests and observers do) dangled.
TEST(itch_builder_queue_of_an_unseen_stock_changes_nothing) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 7, 'B', 100, "X", 10'000);
    feed(b, w);
    const StockBook& s = b.book(1);
    const std::size_t books = b.books().size();
    CHECK(b.queue(5'000, 'B', 10'000).empty());
    CHECK(b.queue(1, 'S', 10'000).empty());
    CHECK_EQ(b.books().size(), books);
    CHECK_EQ(s.best_bid(), 10'000u);  // still the same book, not a moved one
    CHECK((b.queue(1, 'B', 10'000) == std::vector<std::uint64_t>{7}));
}

// The traded shares and notional behind itch_replay's "shares traded" and VWAP
// columns. A C reports its own execution price, which need not be the order's
// display price, and it is that price that traded. An overfill trades only the
// shares that were resting. The differential test cannot see either: the
// engine's C always carries the maker's price and it never overfills.
TEST(itch_builder_counts_traded_shares_at_the_execution_price) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 1, 'B', 300, "X", 100'000);
    w.add(2, 1, 2, 'S', 200, "X", 100'500);
    w.executed(3, 1, 1, 100, 1);                       // 100 at the order's price, 10.0000
    w.executed_with_price(4, 1, 2, 50, 2, 100'400);    // 50 at 10.0400, not the 10.0500 displayed
    w.executed(5, 1, 2, 500, 3);                       // 500 reported, only 150 were left
    feed(b, w);
    const StockBook& s = b.book(1);
    CHECK_EQ(b.stats().overfill, 1u);
    CHECK_EQ(s.executed_shares, 300u);
    CHECK_EQ(s.executed_notional, 100u * 100'000 + 50u * 100'400 + 150u * 100'500);
    CHECK_EQ(s.executed_notional / s.executed_shares, 100'316u);  // the VWAP itch_replay prints: 10.0316
    CHECK(s.asks.empty());
    CHECK_EQ(s.bids.best().total, 200u);
}

TEST(itch_builder_counts_feed_anomalies) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 5, 'S', 100, "X", 100);
    w.executed(2, 1, 99, 10, 1);  // unknown reference
    w.cancel(3, 1, 5, 150);       // more than is resting
    w.add(4, 1, 6, 'S', 100, "X", 100);
    w.add(5, 1, 6, 'S', 100, "X", 100);  // duplicate reference
    feed(b, w);
    CHECK_EQ(b.stats().unknown_ref, 1u);
    CHECK_EQ(b.stats().overfill, 1u);
    CHECK_EQ(b.stats().duplicate_ref, 1u);
}

// Every message names its stock, and the observer's before() is called for that
// stock. An E, C, X, D or U naming an order that is live in another stock used
// to change that other stock's book without its before() and without counting
// anything, so a damaged locate passed --strict. It is now an unknown reference
// for the stock it names, and the order is left as it was.
TEST(itch_builder_skips_an_order_message_for_another_stock) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 5, 'B', 100, "X", 10'000);
    w.add(2, 2, 6, 'S', 100, "Y", 10'100);
    w.executed(3, 2, 5, 10, 1);                    // stock 2, order 5 is stock 1's
    w.executed_with_price(4, 2, 5, 10, 2, 10'000);
    w.cancel(5, 2, 5, 10);
    w.remove(6, 2, 5);
    w.replace(7, 2, 5, 7, 100, 10'050);
    w.remove(8, 1, 6);                             // and the other way round
    feed(b, w);
    CHECK_EQ(b.stats().unknown_ref, 6u);
    CHECK_EQ(b.stats().overfill, 0u);
    CHECK_EQ(b.live_orders(), 2u);
    CHECK(b.order(5) && b.order(5)->shares == 100u);
    CHECK(b.order(6) && b.order(6)->shares == 100u);
    CHECK(b.order(7) == nullptr);
    CHECK(!b.book(1).bids.empty() && b.book(1).bids.best().total == 100u);
    CHECK_EQ(b.book(1).executed_shares, 0u);
    CHECK_EQ(b.book(1).messages, 1u);
    CHECK(!b.book(2).asks.empty() && b.book(2).asks.best().total == 100u);
    CHECK(b.book(2).bids.empty());
    CHECK_EQ(b.book(2).messages, 1u);

    w.executed(9, 1, 5, 10, 3);  // named with its own stock it still applies
    feed(b, w);
    CHECK(b.order(5) && b.order(5)->shares == 90u);
    CHECK_EQ(b.stats().unknown_ref, 6u);
}

// The peak of live orders is what itch_replay reports for the day's memory
// high water mark. It counts orders actually resting: a replace removes the old
// order before it adds the new one, so it never raises the peak, and adds the
// builder skips (a duplicate reference, a bad side) are not orders at all.
TEST(itch_builder_peak_orders_counts_only_orders_resting_at_once) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 5, 'B', 100, "X", 10'000);
    w.add(2, 1, 6, 'B', 100, "X", 10'000);
    w.add(3, 1, 7, 'S', 100, "X", 10'100);
    feed(b, w);
    CHECK_EQ(b.stats().peak_orders, 3u);

    w.remove(4, 1, 5);
    w.remove(5, 1, 6);
    w.add(6, 1, 8, 'B', 100, "X", 9'900);
    feed(b, w);
    CHECK_EQ(b.live_orders(), 2u);
    CHECK_EQ(b.stats().peak_orders, 3u);  // the peak stays where it was

    w.add(7, 1, 9, 'B', 100, "X", 9'900);
    w.replace(8, 1, 7, 10, 100, 10'200);    // three live, and still three through the replace
    w.add(9, 1, 9, 'B', 100, "X", 9'800);   // duplicate reference: skipped
    w.add(10, 1, 11, 'Z', 100, "X", 9'800); // bad side: skipped
    feed(b, w);
    CHECK_EQ(b.live_orders(), 3u);
    CHECK_EQ(b.stats().peak_orders, 3u);

    w.add(11, 1, 12, 'S', 100, "X", 10'300);
    feed(b, w);
    CHECK_EQ(b.stats().peak_orders, 4u);
}

// The slab holds a slot for every order live at once, not every order of the day: a
// delete, a full execution, a cancel down to nothing and the old half of a replace
// all hand their slot back for the next add. A day has hundreds of millions of adds
// but under two million live at peak, so a slab that only grew would need far more
// memory and soon run out of 32 bit indices. A reused slot must also come back with
// no stale links into the queue it was in.
TEST(itch_builder_reuses_the_slots_of_finished_orders) {
    Writer w;
    BookBuilder<> b;
    std::uint64_t t = 1, ref = 1;
    w.add(t++, 1, ref++, 'B', 100, "X", 10'000);  // stays all along, so the queue at 10.00 has a head to link to
    for (int i = 0; i < 1'000; ++i) {
        const std::uint64_t a = ref++, c = ref++;
        w.add(t++, 1, a, 'B', 100, "X", 10'000);
        w.add(t++, 1, c, 'S', 100, "X", 10'100);
        switch (i % 4) {
            case 0: w.remove(t++, 1, a); break;
            case 1: w.executed(t++, 1, a, 100, static_cast<std::uint64_t>(i)); break;
            case 2: w.cancel(t++, 1, a, 100); break;
            default: {
                const std::uint64_t r = ref++;
                w.replace(t++, 1, a, r, 50, 9'900);
                w.remove(t++, 1, r);
            }
        }
        w.remove(t++, 1, c);
    }
    w.add(t++, 1, ref, 'B', 70, "X", 10'000);
    feed(b, w);
    CHECK_EQ(b.stats().peak_orders, 3u);
    CHECK_EQ(b.live_orders(), 2u);
    CHECK_EQ(b.order_slots(), 3u);
    CHECK((b.queue(1, 'B', 10'000) == std::vector<std::uint64_t>{1, ref}));
    CHECK(b.book(1).asks.empty());
    CHECK(b.book(1).bids.find(9'900) == nullptr);
}

// A delete used to be passed down as a cancel of UINT32_MAX shares, so a real X
// for 4,294,967,295 shares was taken for a delete and never counted as an
// overfill, however few shares the order had. It still removes the whole order.
TEST(itch_builder_counts_a_cancel_of_every_32_bit_share_as_an_overfill) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 5, 'S', 100, "X", 10'100);
    w.add(2, 1, 6, 'S', 100, "X", 10'100);
    w.cancel(3, 1, 5, UINT32_MAX);
    w.remove(4, 1, 6);
    feed(b, w);
    CHECK_EQ(b.stats().overfill, 1u);
    CHECK_EQ(b.live_orders(), 0u);
    CHECK(b.book(1).asks.empty());
}

// An X for exactly the shares an order has left is a full cancel by another name, which a feed may send
// instead of a D: the order goes and nothing is wrong with the feed. Only an X for more than is left is an
// overfill. The differential test never reaches the boundary, since the engine's feed sends X only for a
// cut that leaves shares behind, and every hand written X was either a partial cancel or an overfill: with
// the check counting an X of exactly the remainder as an overfill, every test still passed, while such a
// clean full cancel made --strict fail a good day.
TEST(itch_builder_counts_a_cancel_of_exactly_what_is_left_as_no_overfill) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 5, 'B', 300, "X", 10'000);
    w.add(2, 1, 6, 'B', 300, "X", 10'000);
    w.cancel(3, 1, 5, 100);  // 200 left
    w.cancel(4, 1, 5, 200);  // exactly the 200 left: the order is gone, the feed is fine
    feed(b, w);
    CHECK_EQ(b.stats().overfill, 0u);
    CHECK_EQ(b.live_orders(), 1u);
    CHECK_EQ(b.book(1).bids.best().total, 300u);
    CHECK_EQ(b.book(1).bids.best().count, 1u);

    w.cancel(5, 1, 6, 301);  // one share more than is left
    feed(b, w);
    CHECK_EQ(b.stats().overfill, 1u);
    CHECK_EQ(b.live_orders(), 0u);
    CHECK(b.book(1).bids.empty());
}

// ITCH sides are 'B' or 'S'. Anything else used to be read as an ask, so a
// corrupt byte put a phantom order on the wrong side of the book, where it
// could set the best ask and lock or cross it.
TEST(itch_builder_skips_an_add_with_a_bad_side) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 5, 'B', 100, "X", 10'000);
    w.add(2, 1, 6, 'X', 100, "X", 9'900);
    w.add(3, 1, 7, 'b', 100, "X", 10'100);
    feed(b, w);
    CHECK_EQ(b.stats().bad_side, 2u);
    CHECK_EQ(b.live_orders(), 1u);
    CHECK(b.book(1).asks.empty());
    CHECK(b.order(6) == nullptr);
    CHECK(b.order(7) == nullptr);

    // the references were never live, so a later delete for one is an unknown reference
    w.remove(4, 1, 6);
    feed(b, w);
    CHECK_EQ(b.stats().unknown_ref, 1u);
}

// An add for zero shares used to create a level holding one order and no
// shares. It still counted as the touch, so best_bid() reported a price
// nobody was bidding at and the backtest would join it with nothing ahead.
// A replace for zero shares is refused the same way and keeps the old order.
TEST(itch_builder_skips_an_add_or_replace_for_zero_shares) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 5, 'B', 100, "X", 10'000);
    w.add(2, 1, 6, 'B', 0, "X", 10'100);
    feed(b, w);
    CHECK_EQ(b.stats().zero_shares, 1u);
    CHECK_EQ(b.live_orders(), 1u);
    CHECK_EQ(b.book(1).best_bid(), 10'000u);
    CHECK(b.book(1).bids.find(10'100) == nullptr);

    w.replace(3, 1, 5, 7, 0, 10'200);
    feed(b, w);
    CHECK_EQ(b.stats().zero_shares, 2u);
    CHECK_EQ(b.live_orders(), 1u);
    CHECK((b.queue(1, 'B', 10'000) == std::vector<std::uint64_t>{5}));
    CHECK_EQ(b.book(1).bids.best().total, 100u);
    CHECK(b.book(1).bids.find(10'200) == nullptr);
}

// An X for zero shares cancels nothing. It used to count as a message for the
// stock and reach the observer's on_reduce as if the book had changed, while
// an E for zero shares was already refused. It is now skipped and counted the
// same way, and the order keeps its shares and its place.
TEST(itch_builder_skips_a_cancel_for_zero_shares) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 5, 'B', 100, "X", 10'000);
    w.add(2, 1, 6, 'B', 200, "X", 10'000);
    feed(b, w);
    const std::uint64_t before = b.book(1).messages;
    w.cancel(3, 1, 5, 0);
    feed(b, w);
    CHECK_EQ(b.stats().zero_shares, 1u);
    CHECK_EQ(b.stats().overfill, 0u);
    CHECK_EQ(b.book(1).messages, before);
    CHECK_EQ(b.order(5)->shares, 100u);
    CHECK((b.queue(1, 'B', 10'000) == std::vector<std::uint64_t>{5, 6}));
    CHECK_EQ(b.book(1).bids.best().total, 300u);
}

// A P is a trade against a hidden order: it reaches the observer with its side,
// shares and price, counts as a message for the stock, and leaves the visible
// book, its live orders and its traded shares alone. A P for zero shares traded
// nothing, yet it used to reach on_hidden_trade as a trade and count as a
// message for the stock, while an E, C or X for zero shares was already
// skipped. It is now skipped and counted the same way.
TEST(itch_builder_passes_a_hidden_trade_on_and_skips_one_for_zero_shares) {
    struct Hidden {
        std::vector<std::string>* log;
        void before(std::uint64_t, const StockBook&) {}
        void on_add(std::uint64_t, const StockBook&, const BookOrder&) {}
        void on_execute(std::uint64_t, const StockBook&, const BookOrder&, std::uint32_t, std::uint32_t,
                        std::uint32_t) {}
        void on_reduce(std::uint64_t, const StockBook&, const BookOrder&, std::uint32_t, std::uint32_t) {}
        void on_replace(std::uint64_t, const StockBook&, const BookOrder&, const BookOrder&) {}
        void on_hidden_trade(std::uint64_t ts, const StockBook& b, char side, std::uint32_t shares,
                             std::uint32_t price) {
            log->push_back(std::to_string(ts) + " " + b.name() + " " + side + " " + std::to_string(shares) + "@" +
                           std::to_string(price));
        }
    };
    std::vector<std::string> log;
    Writer w;
    BookBuilder<Hidden> b(Hidden{&log});
    w.stock_directory(1, 1, "X");
    w.add(2, 1, 5, 'B', 100, "X", 10'000);
    w.add(3, 1, 6, 'S', 200, "X", 10'100);
    w.hidden_trade(4, 1, 'S', 300, "X", 10'050, 1);
    Framer::each(w.buffer().data(), w.buffer().size(), [&](const Message& m) { b.on(m); });
    w.clear();
    const StockBook& s = b.book(1);
    CHECK((log == std::vector<std::string>{"4 X S 300@10050"}));
    CHECK_EQ(s.messages, 3u);
    CHECK_EQ(s.executed_shares, 0u);
    CHECK_EQ(b.live_orders(), 2u);
    CHECK_EQ(s.bids.best().total, 100u);
    CHECK_EQ(s.asks.best().total, 200u);

    w.hidden_trade(5, 1, 'B', 0, "X", 10'050, 2);
    Framer::each(w.buffer().data(), w.buffer().size(), [&](const Message& m) { b.on(m); });
    CHECK_EQ(log.size(), 1u);
    CHECK_EQ(b.stats().zero_shares, 1u);
    CHECK_EQ(s.messages, 3u);
    CHECK_EQ(b.stats().by_type['P'], 2u);
}

// A non printable C (an execution in a cross, where the buy and the sell orders
// both rest and both get a C for the same shares) still empties the orders but
// is not volume, as the ITCH 5.0 specification says. Counted, the 200 shares
// crossed here showed as 400 traded, and they dragged the VWAP to the cross.
TEST(itch_builder_leaves_non_printable_executions_out_of_traded_shares) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 1, 'B', 300, "X", 100'000);
    w.add(2, 1, 2, 'S', 200, "X", 100'000);
    w.executed(3, 1, 1, 100, 1);                                  // continuous trading: one E for 100
    w.executed_with_price(4, 1, 1, 200, 2, 99'000, 'N');          // the cross, buy side
    w.executed_with_price(5, 1, 2, 200, 2, 99'000, 'N');          // the cross, sell side
    feed(b, w);
    const StockBook& s = b.book(1);
    CHECK(s.bids.empty());
    CHECK(s.asks.empty());
    CHECK_EQ(b.live_orders(), 0u);
    CHECK_EQ(s.messages, 5u);
    CHECK_EQ(s.executed_shares, 100u);
    CHECK_EQ(s.executed_notional, 100u * 100'000);
    CHECK_EQ(b.stats().overfill, 0u);
}

// Price 0 is what best_bid() and best_ask() return for an empty side. An ask
// added at 0 used to become the best ask, so best_ask() said "no asks" while
// the side held an order, and a bid at 0 behind real bids was a level nobody
// could ever trade. A replace to price 0 is refused the same way and keeps the
// old order.
TEST(itch_builder_skips_an_add_or_replace_at_price_zero) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 5, 'S', 100, "X", 10'100);
    w.add(2, 1, 6, 'S', 100, "X", 0);
    w.add(3, 1, 7, 'B', 100, "X", 0);
    feed(b, w);
    CHECK_EQ(b.stats().zero_price, 2u);
    CHECK_EQ(b.live_orders(), 1u);
    CHECK_EQ(b.book(1).best_ask(), 10'100u);
    CHECK_EQ(b.book(1).asks.size(), 1u);
    CHECK(b.book(1).bids.empty());

    w.replace(4, 1, 5, 8, 100, 0);
    feed(b, w);
    CHECK_EQ(b.stats().zero_price, 3u);
    CHECK_EQ(b.live_orders(), 1u);
    CHECK((b.queue(1, 'S', 10'100) == std::vector<std::uint64_t>{5}));
    CHECK(b.order(8) == nullptr);
}

// A reference the index cannot hold is a corrupt feed and throws, but it must
// throw before anything changes: a replay that catches the error (or a test
// that inspects the book afterwards) must not find an order linked into a
// level that the index has no record of, or a replaced order already gone.
TEST(itch_builder_rejects_out_of_range_reference_without_side_effects) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 5, 'B', 100, "X", 10'000);
    feed(b, w);
    const std::uint64_t too_big = RefIndex::kMaxRef;

    auto throws = [&](Writer& wr) {
        bool threw = false;
        try {
            feed(b, wr);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        wr.clear();
        return threw;
    };

    w.add(2, 1, too_big, 'B', 300, "X", 10'100);
    CHECK(throws(w));
    CHECK_EQ(b.live_orders(), 1u);
    CHECK(b.book(1).bids.find(10'100) == nullptr);
    CHECK_EQ(b.book(1).bids.size(), 1u);

    w.replace(3, 1, 5, too_big, 200, 10'200);
    CHECK(throws(w));
    CHECK_EQ(b.live_orders(), 1u);
    CHECK((b.queue(1, 'B', 10'000) == std::vector<std::uint64_t>{5}));
    CHECK_EQ(b.book(1).bids.best().total, 100u);
    CHECK(b.book(1).bids.find(10'200) == nullptr);
}

// U whose new reference is already a live order is a corrupt feed. It used
// to delete the old order and then drop the add as a duplicate, so one bad
// message silently cost a resting order. Now it is counted and changes
// nothing, like an out of range reference.
TEST(itch_builder_replace_onto_live_reference_keeps_old_order) {
    Writer w;
    BookBuilder<> b;
    w.add(1, 1, 5, 'B', 100, "X", 10'000);
    w.add(2, 1, 6, 'B', 300, "X", 9'900);
    w.replace(3, 1, 5, 6, 200, 10'100);
    feed(b, w);
    CHECK_EQ(b.stats().duplicate_ref, 1u);
    CHECK_EQ(b.live_orders(), 2u);
    CHECK((b.queue(1, 'B', 10'000) == std::vector<std::uint64_t>{5}));
    CHECK_EQ(b.order(6)->shares, 300u);
    CHECK_EQ(b.order(6)->price, 9'900u);
    CHECK(b.book(1).bids.find(10'100) == nullptr);

    // replacing an order with its own reference is still a plain replace
    w.clear();
    w.replace(4, 1, 5, 5, 50, 10'050);
    feed(b, w);
    CHECK_EQ(b.stats().duplicate_ref, 1u);
    const BookOrder* o5 = b.order(5);
    CHECK(o5 != nullptr);
    if (o5) CHECK_EQ(o5->price, 10'050u);
    CHECK(b.book(1).bids.find(10'000) == nullptr);
}

// A U reaches the observer once, through on_replace, with the old order and the
// shares it had, the new order, and the book already holding the new order and
// not the old. Not as on_reduce then on_add as well, which an observer counting
// events would see twice, and not at all for a U the builder skips.
TEST(itch_builder_tells_the_observer_about_a_replace_once) {
    struct Log {
        std::vector<std::string>* log;
        void before(std::uint64_t, const StockBook&) {}
        void on_add(std::uint64_t, const StockBook&, const BookOrder& o) { log->push_back("add " + std::to_string(o.ref)); }
        void on_execute(std::uint64_t, const StockBook&, const BookOrder&, std::uint32_t, std::uint32_t,
                        std::uint32_t) {}
        void on_reduce(std::uint64_t, const StockBook&, const BookOrder& o, std::uint32_t shares, std::uint32_t) {
            log->push_back("reduce " + std::to_string(o.ref) + " " + std::to_string(shares));
        }
        void on_replace(std::uint64_t, const StockBook& b, const BookOrder& old_order, const BookOrder& new_order) {
            const PxLevel* lv = b.bids.find(new_order.price);
            log->push_back("replace " + std::to_string(old_order.ref) + "x" + std::to_string(old_order.shares) + "@" +
                           std::to_string(old_order.price) + " -> " + std::to_string(new_order.ref) + "x" +
                           std::to_string(new_order.shares) + "@" + std::to_string(new_order.price) + " book " +
                           std::to_string(b.best_bid()) + " " + std::to_string(lv ? lv->total : 0));
        }
        void on_hidden_trade(std::uint64_t, const StockBook&, char, std::uint32_t, std::uint32_t) {}
    };
    std::vector<std::string> log;
    Writer w;
    BookBuilder<Log> b(Log{&log});
    w.add(1, 1, 5, 'B', 100, "X", 10'000);
    w.add(2, 1, 6, 'B', 300, "X", 9'900);
    w.replace(3, 1, 5, 7, 250, 10'100);  // a real replace
    w.replace(4, 1, 7, 6, 50, 10'200);   // onto a live reference: skipped
    w.replace(5, 1, 7, 8, 0, 10'200);    // for zero shares: skipped
    w.replace(6, 1, 9, 10, 50, 10'200);  // of an order that does not exist: skipped
    Framer::each(w.buffer().data(), w.buffer().size(), [&](const Message& m) { b.on(m); });
    CHECK((log == std::vector<std::string>{"add 5", "add 6", "replace 5x100@10000 -> 7x250@10100 book 10100 250"}));
    CHECK_EQ(b.live_orders(), 2u);
    CHECK(b.book(1).bids.find(10'000) == nullptr);
}

TEST(itch_differential_against_the_matching_engine) {
    for (std::uint64_t seed : {1u, 2u, 3u}) {
        SyntheticSession session(40, seed);
        BookBuilder<> builder;
        feed(builder, session.writer());
        bool ok = true;
        std::string why;
        for (int step = 0; step < 60'000 && ok; ++step) {
            std::size_t i = session.step();
            feed(builder, session.writer());
            ok = same_book(session.book(i), builder, session.locate(i), step % 16 == 0 ? 1000 : 2, &why);
            if (!ok) std::printf("  seed %llu step %d stock %zu: %s\n", static_cast<unsigned long long>(seed), step, i,
                                 why.c_str());
        }
        for (std::size_t i = 0; i < session.stocks() && ok; ++i) ok = same_book(session.book(i), builder, session.locate(i), 1000, &why);
        CHECK(ok);
        CHECK_EQ(builder.stats().unknown_ref, 0u);
        CHECK_EQ(builder.stats().overfill, 0u);
        CHECK_EQ(builder.stats().duplicate_ref, 0u);
        // The builder skips a message for no shares, at price 0 or with a bad side, so the books still match
        // the engine's; only these counts, which itch_replay --strict fails on, show the feed was not clean.
        CHECK_EQ(builder.stats().zero_shares, 0u);
        CHECK_EQ(builder.stats().zero_price, 0u);
        CHECK_EQ(builder.stats().bad_side, 0u);
        CHECK(builder.stats().by_type['U'] > 1000);
        CHECK(builder.stats().by_type['X'] > 1000);
        CHECK(builder.stats().by_type['C'] > 1000);
    }
}

// A locate is 16 bits and an ITCH price 32 bits with four decimals: a session the feed cannot describe
// is refused up front. 0 stocks used to divide by zero in step(), a ladder over 42,949,672 cents wrapped
// px() so the feed carried other prices than the engine's, and one under 100 ticks clamped the mid's
// walk to an empty range.
TEST(itch_synthetic_session_refuses_what_the_feed_cannot_carry) {
    auto refused = [](int stocks, me::Price ticks) {
        try {
            SyntheticSession s(stocks, 1, ticks);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    CHECK(refused(0, 8'000));
    CHECK(refused(-1, 8'000));
    CHECK(refused(65'536, SyntheticSession::kMinTicks));
    CHECK(refused(1, 99));
    CHECK(refused(1, 0));
    CHECK(refused(1, SyntheticSession::kMaxTicks + 1));
    CHECK_EQ(EngineToItch::px(SyntheticSession::kMaxTicks) / 100, static_cast<std::uint32_t>(SyntheticSession::kMaxTicks));

    // The smallest ladder still runs, and the feed still rebuilds the engine's book.
    SyntheticSession session(2, 5, SyntheticSession::kMinTicks);
    BookBuilder<> builder;
    feed(builder, session.writer());
    bool ok = true;
    std::string why;
    for (int step = 0; step < 5'000 && ok; ++step) {
        std::size_t i = session.step();
        feed(builder, session.writer());
        ok = same_book(session.book(i), builder, session.locate(i), 1000, &why);
    }
    if (!ok) std::printf("  %s\n", why.c_str());
    CHECK(ok);
}

// itch_replay --synthetic: a session of N messages is about N messages, all stamped within the trading
// day. It used to be paced for 10 hours and to run 10,000 commands between checks of the count, so
// 5,000 messages came out as 11,133 stamped up to 29.8 hours after midnight, and every session ran
// past the 16:00 close.
TEST(itch_synthetic_day_writes_about_what_was_asked_within_the_trading_day) {
    constexpr std::uint64_t kOpen = 34'200'000'000'000ULL, kClose = 57'600'000'000'000ULL;
    for (std::uint64_t want : {5'000ULL, 60'000ULL}) {
        SyntheticSession session(10, 7);
        std::vector<std::uint8_t> bytes;
        const std::uint64_t n = write_synthetic_day(session, want, [&](const std::uint8_t* p, std::size_t k) {
            bytes.insert(bytes.end(), p, p + k);
        });
        const auto msgs = parse_all(bytes);
        CHECK_EQ(n, msgs.size());
        CHECK(n >= want);
        CHECK(n <= want + want / 100);
        std::uint64_t first = UINT64_MAX, last = 0;
        for (const Message& m : msgs) {
            first = std::min(first, m.timestamp());
            last = std::max(last, m.timestamp());
        }
        CHECK(first > kOpen);
        CHECK(last < kClose);
        CHECK(last > kClose - 2 * 3'600'000'000'000ULL);  // and it does fill the day
    }
}

// on_batch is what itch_replay and mm_backtest use by default: the same
// messages as on(), but with the index slot and the order for messages further
// ahead prefetched while the current one is applied. A prefetch may only ever
// be a hint, so feeding a day through on_batch, in batches of any size, must
// leave exactly the books, queues and counters that on() leaves.
TEST(itch_batched_replay_matches_message_by_message) {
    SyntheticSession session(30, 7);
    for (int step = 0; step < 40'000; ++step) session.step();
    const auto& feed_bytes = session.writer().buffer();
    std::vector<Message> msgs;
    Framer::each(feed_bytes.data(), feed_bytes.size(), [&](const Message& m) { msgs.push_back(m); });

    BookBuilder<> one;
    for (const Message& m : msgs) one.on(m);

    BookBuilder<> batched;
    std::mt19937_64 rng(11);
    for (std::size_t i = 0; i < msgs.size();) {
        std::size_t k = std::min<std::size_t>(msgs.size() - i, 1 + rng() % (rng() % 4 == 0 ? 3 : 4000));
        batched.on_batch(msgs.data() + i, k);
        i += k;
    }

    CHECK_EQ(batched.stats().messages, one.stats().messages);
    CHECK_EQ(batched.stats().unknown_ref, one.stats().unknown_ref);
    CHECK_EQ(batched.stats().overfill, one.stats().overfill);
    CHECK_EQ(batched.stats().duplicate_ref, one.stats().duplicate_ref);
    CHECK_EQ(batched.live_orders(), one.live_orders());
    CHECK(batched.live_orders() > 1000);
    bool same = batched.books().size() == one.books().size();
    for (std::size_t b = 0; same && b < one.books().size(); ++b) {
        const StockBook &want = one.books()[b], &got = batched.books()[b];
        same = want.messages == got.messages && want.executed_shares == got.executed_shares &&
               want.executed_notional == got.executed_notional;
        for (char side : {'B', 'S'}) {
            const LevelSide &w = want.side(side), &g = got.side(side);
            if (!same || w.size() != g.size()) {
                same = false;
                break;
            }
            for (std::size_t i = 0; same && i < w.size(); ++i) {
                same = w.at(i).price == g.at(i).price && w.at(i).total == g.at(i).total && w.at(i).count == g.at(i).count;
                const auto loc = static_cast<std::uint16_t>(b);
                same = same && one.queue(loc, side, w.at(i).price) == batched.queue(loc, side, g.at(i).price);
            }
        }
    }
    CHECK(same);
}

// before() is how an observer acts on the book as it was just before a message
// changes it: the backtest applies a quote change that has reached the exchange
// there. It must come once for every message that changes a book, an F (an add
// with attribution) as much as an A, and for nothing else. No test looked at
// when it was called, so leaving out the F, which would hold a quote change back
// until the stock's next message on a day of attributed adds, passed them all,
// as did calling it for a system event or a directory message.
TEST(itch_builder_calls_before_for_every_book_message_and_only_those) {
    struct Before {
        std::vector<std::string>* log;
        void before(std::uint64_t ts, const StockBook& b) {
            log->push_back(std::to_string(ts) + " " + b.name() + " asks " + std::to_string(b.asks.size()));
        }
        void on_add(std::uint64_t, const StockBook&, const BookOrder&) {}
        void on_execute(std::uint64_t, const StockBook&, const BookOrder&, std::uint32_t, std::uint32_t,
                        std::uint32_t) {}
        void on_reduce(std::uint64_t, const StockBook&, const BookOrder&, std::uint32_t, std::uint32_t) {}
        void on_replace(std::uint64_t, const StockBook&, const BookOrder&, const BookOrder&) {}
        void on_hidden_trade(std::uint64_t, const StockBook&, char, std::uint32_t, std::uint32_t) {}
    };
    std::vector<std::string> log;
    Writer w;
    BookBuilder<Before> b(Before{&log});
    w.system_event(1, 'O');
    w.stock_directory(2, 7, "AAPL");
    w.add(3, 7, 1001, 'B', 300, "AAPL", 1'234'500);
    w.add(4, 7, 1002, 'S', 200, "AAPL", 1'235'000, true);  // an F: the ask is not there yet when before() runs
    w.executed(5, 7, 1001, 100, 9);
    w.executed_with_price(6, 7, 1002, 50, 10, 1'234'900);
    w.cancel(7, 7, 1001, 20);
    w.replace(8, 7, 1002, 1003, 100, 1'236'000);
    w.remove(9, 7, 1001);
    w.hidden_trade(10, 7, 'S', 77, "AAPL", 1'234'700, 11);
    w.system_event(11, 'C');
    Framer::each(w.buffer().data(), w.buffer().size(), [&](const Message& m) { b.on(m); });
    const std::vector<std::string> want = {"3 AAPL asks 0", "4 AAPL asks 0", "5 AAPL asks 1", "6 AAPL asks 1",
                                           "7 AAPL asks 1", "8 AAPL asks 1", "9 AAPL asks 1", "10 AAPL asks 1"};
    CHECK_EQ(log.size(), want.size());
    for (std::size_t i = 0; i < want.size() && i < log.size(); ++i) CHECK(log[i] == want[i]);
}
