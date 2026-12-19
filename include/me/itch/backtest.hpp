#pragma once

// A passive market making backtest that runs on the order by order book.
//
// The strategy is deliberately simple: post one lot at the best bid and one at
// the best ask, follow the touch, and stop adding to a side once inventory hits
// a limit. What matters is how fills are simulated, because that is where most
// backtests of passive strategies go wrong.
//
// Queue position. Our order is not in the real book. When it joins a level,
// every share already resting there is ahead of it. Ahead shares only go away
// when those specific orders (identified by arrival sequence) are executed or
// cancelled. Once nothing is ahead, an execution against an order that arrived
// after ours means the aggressor would have reached us first, so we fill
// instead. An execution at a worse price on our side means the aggressor swept
// through our level, so we fill completely.
//
// Latency. Every quote, cancel and replace takes effect `latency_ns` after the
// decision, and the old quote stays live until then, so it can still be hit
// while we are trying to move it. Changes reach the exchange in the order they
// were decided, each at its own time: a later one never delays an earlier one.
//
// Markouts. For each fill, the mid price 100 ms, 1 s and 10 s later shows how
// much the fill was adverse selection (we bought just before the price fell).
//
// Assumptions, stated rather than hidden: our orders are small enough not to
// change anyone else's behaviour, queue position at a level follows strict
// price time priority (no hidden or midpoint orders jump ahead), and the maker
// rebate is a flat amount per share.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "book_builder.hpp"

namespace me::itch {

struct MmConfig {
    std::uint32_t lot = 100;              // shares per quote
    std::int64_t max_inventory = 500;     // stop adding to a side beyond this many shares
    std::uint64_t latency_ns = 50'000;    // decision to effect, both ways
    double rebate_per_share = 0.0020;     // dollars per share filled passively
    std::uint64_t start_ns = 34'200'000'000'000ULL;  // 09:30:00
    std::uint64_t stop_ns = 57'540'000'000'000ULL;   // 15:59:00, then stop quoting
};

// Splits a --symbols list into names as the feed spells them. Spaces around a
// name are dropped: "AAPL, MSFT" (typed with a space after the comma) used to
// ask for " MSFT", which no stock is called, so the whole day was replayed for
// a report with that row missing. A name that still cannot match anything is
// refused before the replay: an empty one ("A,,B" or a trailing comma), one
// with a space inside, or one longer than ITCH's 8 character stock field.
// Nasdaq lists every stock in upper case, so "aapl" is read as AAPL rather
// than replaying the whole day for a report with no row for it.
// Returns "" with the names appended to out, or why the list was refused.
inline std::string parse_symbols(const std::string& list, std::vector<std::string>& out) {
    std::size_t start = 0;
    for (;;) {
        const std::size_t comma = list.find(',', start);
        std::string s = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const std::size_t first = s.find_first_not_of(" \t"), last = s.find_last_not_of(" \t");
        s = first == std::string::npos ? "" : s.substr(first, last - first + 1);
        if (s.empty()) return "empty symbol in --symbols " + list;
        if (s.find_first_of(" \t") != std::string::npos) return "symbol '" + s + "' has a space in it";
        if (s.size() > 8) return "symbol " + s + " is longer than ITCH's 8 characters";
        for (char& c : s)
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        out.push_back(s);
        if (comma == std::string::npos) return "";
        start = comma + 1;
    }
}

struct Fill {
    std::uint64_t ts;
    char side;  // 'B' we bought, 'S' we sold
    std::uint32_t price;
    std::uint32_t shares;
    std::array<double, 3> markout{};  // dollars per share at +100 ms, +1 s, +10 s (positive is good for us)
    int marked = 0;
};

class MarketMaker {
public:
    static constexpr std::array<std::uint64_t, 3> kHorizons = {100'000'000ULL, 1'000'000'000ULL, 10'000'000'000ULL};

    struct Quote {
        bool live = false;
        std::uint32_t price = 0;
        std::uint32_t remaining = 0;
        std::uint64_t ahead = 0;     // shares resting ahead of us at our price
        std::uint64_t join_seq = 0;  // orders with seq <= this were there before us
        // Changes sent but not yet at the exchange, oldest first. Each becomes effective at its own `at`,
        // so a later decision never holds back one already on its way.
        struct Change {
            std::uint64_t at;
            std::uint32_t target;  // 0 = cancel
        };
        std::deque<Change> sent;
        bool pending() const { return !sent.empty(); }
        std::uint32_t target() const { return sent.empty() ? 0 : sent.back().target; }  // the latest decision
    };

    struct State {
        std::string symbol;
        Quote bid, ask;
        std::int64_t inventory = 0;
        std::int64_t cash = 0;  // price units (dollars x 10^4) x shares
        std::uint64_t filled_shares = 0;
        std::int64_t max_abs_inventory = 0;
        std::uint64_t quote_updates = 0;
        std::vector<Fill> fills;
        std::size_t next_mark[3] = {0, 0, 0};
        // bid + ask (twice the mid), last seen during trading hours. 64 bits: two 32 bit prices near
        // $300,000 (Berkshire A) already sum past 2^32.
        std::uint64_t last_mid2 = 0;
    };

    MarketMaker(MmConfig cfg, std::vector<std::string> symbols)
        : cfg_(cfg), wanted_(symbols.begin(), symbols.end()) {}

    // --- observer interface (called by BookBuilder)

    void before(std::uint64_t ts, const StockBook& b) {
        State* s = state_for(b);
        if (!s) return;
        apply_due(ts, b, s->bid, 'B');
        apply_due(ts, b, s->ask, 'S');
        mark(ts, *s, b);
    }

    void on_add(std::uint64_t ts, const StockBook& b, const BookOrder& o) {
        last_seq_ = o.seq;
        after(ts, b);
    }

    void on_execute(std::uint64_t ts, const StockBook& b, const BookOrder& o, std::uint32_t shares, std::uint32_t,
                    std::uint32_t) {
        if (State* s = state_for(b)) {
            Quote& q = o.side == 'B' ? s->bid : s->ask;
            if (q.live) {
                const bool worse = o.side == 'B' ? o.price < q.price : o.price > q.price;
                if (o.price == q.price) {
                    if (o.seq <= q.join_seq || q.ahead > 0) {
                        // An order ahead of us traded. (An order behind us trading while shares are still
                        // ahead cannot happen under price time priority; if it does, assume conservatively
                        // that it used up queue ahead of us rather than reaching us.)
                        q.ahead -= std::min<std::uint64_t>(q.ahead, shares);
                    } else {  // nothing ahead and the aggressor reached an order behind us: it would have hit us
                        fill(ts, *s, q, o.side, std::min(shares, q.remaining));
                    }
                } else if (worse) {  // swept through our level
                    fill(ts, *s, q, o.side, q.remaining);
                }
            }
        }
        after(ts, b);
    }

    void on_reduce(std::uint64_t ts, const StockBook& b, const BookOrder& o, std::uint32_t shares, std::uint32_t) {
        left_queue(b, o, shares);
        after(ts, b);
    }

    // A U is one change: the old order leaves our queue (losing its priority) and the new one joins
    // the back of its level. Steering in between, as when a U arrived as a delete then an add, saw a
    // book that never existed: with the old order alone at the touch, the touch moved away and came
    // back, so a quote at the front of the queue was pulled and re-joined behind the new order, and
    // two quote updates were counted for a book that did not change.
    void on_replace(std::uint64_t ts, const StockBook& b, const BookOrder& old_order, const BookOrder& new_order) {
        left_queue(b, old_order, old_order.shares);
        last_seq_ = new_order.seq;
        after(ts, b);
    }

    void on_hidden_trade(std::uint64_t, const StockBook&, char, std::uint32_t, std::uint32_t) {}

    // --- results

    const std::vector<State>& states() const { return states_; }

    // Requested symbols that never had order activity in the feed (a typo, a
    // lower case name passed in directly rather than through parse_symbols, or
    // a stock that did not trade that day), sorted. Their
    // rows are simply missing from states(), so the caller should say so.
    std::vector<std::string> not_seen() const {
        std::vector<std::string> out;
        for (const std::string& w : wanted_) {
            bool seen = false;
            for (const State& s : states_) seen = seen || s.symbol == w;
            if (!seen) out.push_back(w);
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    struct Summary {
        std::string symbol;
        std::uint64_t fills, shares, updates;
        std::int64_t inventory, max_inventory;
        double spread_pnl, rebates, net_pnl;  // dollars, inventory marked at the last mid
        std::array<double, 3> markout;       // average dollars per share
    };

    Summary summary(const State& s) const {
        Summary r{s.symbol, s.fills.size(), s.filled_shares, s.quote_updates, s.inventory, s.max_abs_inventory,
                  0, 0, 0, {}};
        const double mark = s.last_mid2 / 2.0;
        r.spread_pnl = (static_cast<double>(s.cash) + static_cast<double>(s.inventory) * mark) / 1e4;
        r.rebates = cfg_.rebate_per_share * static_cast<double>(s.filled_shares);
        r.net_pnl = r.spread_pnl + r.rebates;
        for (int h = 0; h < 3; ++h) {
            double sum = 0, shares = 0;
            for (const Fill& f : s.fills)
                if (f.marked > h) {
                    sum += f.markout[static_cast<std::size_t>(h)] * f.shares;
                    shares += f.shares;
                }
            r.markout[static_cast<std::size_t>(h)] = shares > 0 ? sum / shares : 0;
        }
        return r;
    }

private:
    State* state_for(const StockBook& b) {
        if (b.locate >= index_.size()) index_.resize(static_cast<std::size_t>(b.locate) + 1, kUnseen);
        int& slot = index_[b.locate];
        if (slot == kUnseen) {
            if (b.symbol[0] == ' ') return nullptr;  // directory message not seen yet
            if (!wanted_.count(b.name())) {
                slot = kIgnored;
            } else {
                states_.push_back(State{});
                states_.back().symbol = b.name();
                slot = static_cast<int>(states_.size() - 1);
            }
        }
        return slot < 0 ? nullptr : &states_[static_cast<std::size_t>(slot)];
    }

    static constexpr int kUnseen = -2, kIgnored = -1;

    // Shares of an order that was ahead of our quote have left the queue.
    void left_queue(const StockBook& b, const BookOrder& o, std::uint32_t shares) {
        if (State* s = state_for(b)) {
            Quote& q = o.side == 'B' ? s->bid : s->ask;
            if (q.live && o.price == q.price && o.seq <= q.join_seq) q.ahead -= std::min<std::uint64_t>(q.ahead, shares);
        }
    }

    bool trading(std::uint64_t ts) const { return ts >= cfg_.start_ns && ts < cfg_.stop_ns; }

    // After the real book changed: follow the touch with each side's quote.
    void after(std::uint64_t ts, const StockBook& b) {
        State* s = state_for(b);
        if (!s) return;
        const std::uint32_t bb = b.best_bid(), ba = b.best_ask();
        if (bb && ba && ba > bb && trading(ts)) s->last_mid2 = std::uint64_t{bb} + ba;
        steer(ts, *s, s->bid, 'B', bb, ba);
        steer(ts, *s, s->ask, 'S', bb, ba);
    }

    void steer(std::uint64_t ts, State& s, Quote& q, char side, std::uint32_t bb, std::uint32_t ba) {
        std::uint32_t want = 0;
        const bool book_ok = bb && ba && ba > bb && trading(ts);
        const std::uint32_t have = q.pending() ? q.target() : (q.live ? q.price : 0);
        if (book_ok) {
            const std::int64_t lot = cfg_.lot;
            const std::int64_t position = side == 'B' ? s.inventory : -s.inventory;  // toward this side's limit
            if (position + lot <= cfg_.max_inventory) want = side == 'B' ? bb : ba;
            // A new quote lands only after the latency, and until then the live quote and every quote still on
            // its way can fill, each for what it has left or a whole lot. Checking only the inventory let a
            // quote filled while being moved be followed by the moved one: 200 shares bought at a 100 limit.
            if (want != 0 && want != have) {
                std::int64_t exposure = q.live ? static_cast<std::int64_t>(q.remaining) : 0;
                for (const Quote::Change& c : q.sent) exposure += c.target ? lot : 0;
                if (position + exposure + lot > cfg_.max_inventory) want = 0;
            }
        }
        if (have == want) return;
        // A quote better than the touch means the level we joined emptied around us: step back to the real touch.
        // Saturate: a latency near 2^64 ns (mm_backtest accepts up to 2^64 / 1000 us) wrapped the sum
        // to a time in the past, so the quote went live at once instead of never.
        // A change still on its way is kept, not overwritten: overwriting pushed its effect back to this
        // decision's time, so while the touch kept moving faster than the latency, a quote being pulled
        // stayed live (and could be filled) long after the pull would have reached the exchange.
        q.sent.push_back({cfg_.latency_ns > UINT64_MAX - ts ? UINT64_MAX : ts + cfg_.latency_ns, want});
        ++s.quote_updates;
    }

    // A change we decided on earlier reaches the exchange now. Uses the book as
    // it is just before the current message.
    void apply_due(std::uint64_t ts, const StockBook& b, Quote& q, char side) {
        if (q.sent.empty() || q.sent.front().at > ts) return;
        // Every change due by now took effect since this stock's last message, so the book did not change
        // between them and only the last one is in force.
        std::uint32_t target = 0;
        while (!q.sent.empty() && q.sent.front().at <= ts) {
            target = q.sent.front().target;
            q.sent.pop_front();
        }
        q.live = false;
        if (target == 0) return;
        // A buy at or above the current ask would take liquidity: as a post only order it is rejected.
        const std::uint32_t bb = b.best_bid(), ba = b.best_ask();
        if (side == 'B' ? (ba && target >= ba) : (bb && target <= bb)) return;
        const PxLevel* lv = b.side(side).find(target);
        q.live = true;
        q.price = target;
        q.remaining = cfg_.lot;
        q.ahead = lv ? lv->total : 0;
        q.join_seq = last_seq_;
    }

    void fill(std::uint64_t ts, State& s, Quote& q, char resting_side, std::uint32_t shares) {
        if (shares == 0) return;
        const std::int64_t signed_shares = resting_side == 'B' ? shares : -static_cast<std::int64_t>(shares);
        s.inventory += signed_shares;
        s.cash -= signed_shares * static_cast<std::int64_t>(q.price);
        s.filled_shares += shares;
        s.max_abs_inventory = std::max<std::int64_t>(s.max_abs_inventory, s.inventory < 0 ? -s.inventory : s.inventory);
        s.fills.push_back(Fill{ts, resting_side, q.price, shares});
        q.remaining -= shares;
        if (q.remaining == 0) q.live = false;  // the next book update re-quotes
    }

    void mark(std::uint64_t ts, State& s, const StockBook& b) {
        const std::uint32_t bb = b.best_bid(), ba = b.best_ask();
        if (!(bb && ba && ba > bb)) return;
        const double mid = (static_cast<double>(bb) + ba) / 2.0;
        for (std::size_t h = 0; h < 3; ++h) {
            while (s.next_mark[h] < s.fills.size() && s.fills[s.next_mark[h]].ts + kHorizons[h] <= ts) {
                Fill& f = s.fills[s.next_mark[h]++];
                const double sign = f.side == 'B' ? 1.0 : -1.0;
                f.markout[h] = sign * (mid - f.price) / 1e4;
                f.marked = static_cast<int>(h) + 1 > f.marked ? static_cast<int>(h) + 1 : f.marked;
            }
        }
    }

    MmConfig cfg_;
    std::unordered_set<std::string> wanted_;
    std::vector<State> states_;
    std::vector<int> index_;  // by stock locate: state index, kUnseen or kIgnored
    std::uint64_t last_seq_ = 0;
};

}  // namespace me::itch
