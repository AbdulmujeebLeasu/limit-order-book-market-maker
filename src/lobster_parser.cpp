#include "lob/lobster_parser.hpp"

#include <charconv>
#include <cmath>
#include <fstream>
#include <stdexcept>

namespace lob {

namespace {

constexpr PriceTicks kLobsterDummyAsk = 9999999999LL;
constexpr PriceTicks kLobsterDummyBid = -9999999999LL;

inline std::string_view next_field(std::string_view& sv) noexcept {
    const size_t pos = sv.find(',');
    if (pos == std::string_view::npos) {
        std::string_view res = sv;
        sv = {};
        return res;
    }
    std::string_view res = sv.substr(0, pos);
    sv.remove_prefix(pos + 1);
    return res;
}

inline void trim_cr(std::string_view& sv) noexcept {
    while (!sv.empty() && (sv.back() == '\r' || sv.back() == '\n' || sv.back() == ' ')) {
        sv.remove_suffix(1);
    }
    while (!sv.empty() && sv.front() == ' ') {
        sv.remove_prefix(1);
    }
}

template <typename IntT>
inline bool parse_int(std::string_view sv, IntT& out) noexcept {
    trim_cr(sv);
    if (sv.empty()) {
        return false;
    }
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
    return ec == std::errc{} && ptr == sv.data() + sv.size();
}

inline bool parse_timestamp_sec(std::string_view sv,
                                Timestamp& out_ns,
                                double& out_sec) noexcept {
    trim_cr(sv);
    if (sv.empty()) {
        return false;
    }
    const size_t dot = sv.find('.');
    uint64_t secs = 0;
    uint64_t frac_ns = 0;

    if (dot == std::string_view::npos) {
        if (!parse_int(sv, secs)) return false;
    } else {
        if (!parse_int(sv.substr(0, dot), secs)) return false;
        std::string_view frac = sv.substr(dot + 1);
        uint64_t scale = 1'000'000'000ULL;
        for (size_t i = 0; i < frac.size() && i < 9; ++i) {
            const char c = frac[i];
            if (c < '0' || c > '9') return false;
            scale /= 10ULL;
            frac_ns += static_cast<uint64_t>(c - '0') * scale;
        }
    }
    out_ns = secs * 1'000'000'000ULL + frac_ns;
    out_sec = static_cast<double>(secs) + static_cast<double>(frac_ns) * 1e-9;
    return true;
}

}  // namespace

bool LobsterParser::parse_message_line(std::string_view line, LobsterMessage& out) noexcept {
    trim_cr(line);
    if (line.empty()) {
        return false;
    }

    const auto f_time = next_field(line);
    const auto f_type = next_field(line);
    const auto f_id = next_field(line);
    const auto f_size = next_field(line);
    const auto f_price = next_field(line);
    const auto f_dir = next_field(line);

    int type_val = 0;
    int dir_val = 0;
    if (!parse_timestamp_sec(f_time, out.timestamp_ns, out.time_sec)) return false;
    if (!parse_int(f_type, type_val)) return false;
    if (!parse_int(f_id, out.order_id)) return false;
    if (!parse_int(f_size, out.size)) return false;
    if (!parse_int(f_price, out.price_ticks)) return false;
    if (!parse_int(f_dir, dir_val)) return false;

    if (type_val < 1 || type_val > 7) {
        return false;
    }
    out.type = static_cast<LobsterEventType>(type_val);
    out.side = (dir_val >= 0) ? Side::Bid : Side::Ask;
    return true;
}

bool LobsterParser::parse_orderbook_line(std::string_view line,
                                         size_t levels,
                                         LobsterBookRow& out) {
    trim_cr(line);
    if (line.empty()) {
        return false;
    }
    out.asks.clear();
    out.bids.clear();
    out.asks.reserve(levels);
    out.bids.reserve(levels);

    for (size_t i = 0; i < levels; ++i) {
        PriceTicks ask_p = 0;
        Qty ask_s = 0;
        PriceTicks bid_p = 0;
        Qty bid_s = 0;

        if (!parse_int(next_field(line), ask_p)) return false;
        if (!parse_int(next_field(line), ask_s)) return false;
        if (!parse_int(next_field(line), bid_p)) return false;
        if (!parse_int(next_field(line), bid_s)) return false;

        if (ask_s > 0 && ask_p < kLobsterDummyAsk) {
            out.asks.push_back(LevelSnapshot{ask_p, ask_s, 1});
        }
        if (bid_s > 0 && bid_p > kLobsterDummyBid) {
            out.bids.push_back(LevelSnapshot{bid_p, bid_s, 1});
        }
    }
    return true;
}

std::vector<LobsterMessage> LobsterParser::load_messages(const std::string& path,
                                                         size_t max_rows) {
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs) {
        throw std::runtime_error("Failed to open LOBSTER message file: " + path);
    }
    std::vector<LobsterMessage> rows;
    rows.reserve(max_rows > 0 ? max_rows : 250'000);

    std::string line;
    LobsterMessage msg{};
    while (std::getline(ifs, line)) {
        if (parse_message_line(line, msg)) {
            rows.push_back(msg);
            if (max_rows > 0 && rows.size() >= max_rows) {
                break;
            }
        }
    }
    return rows;
}

std::vector<LobsterBookRow> LobsterParser::load_orderbook(const std::string& path,
                                                          size_t levels,
                                                          size_t max_rows) {
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs) {
        throw std::runtime_error("Failed to open LOBSTER orderbook file: " + path);
    }
    std::vector<LobsterBookRow> rows;
    rows.reserve(max_rows > 0 ? max_rows : 250'000);

    std::string line;
    while (std::getline(ifs, line)) {
        LobsterBookRow row;
        if (parse_orderbook_line(line, levels, row)) {
            rows.push_back(std::move(row));
            if (max_rows > 0 && rows.size() >= max_rows) {
                break;
            }
        }
    }
    return rows;
}

LobsterReplayer::LobsterReplayer(OrderBook& book) : book_(book) {}

void LobsterReplayer::seed_initial_snapshot(const LobsterBookRow& initial_row,
                                            const LobsterMessage* first_msg) {
    book_.clear();
    premarket_orders_.clear();
    next_synthetic_id_ = kSyntheticBaseId;
    premarket_adjustments_ = 0;

    bool first_msg_seeded = false;

    auto seed_side = [&](Side side, const std::vector<LevelSnapshot>& lvls) {
        for (const auto& lvl : lvls) {
            Qty premarket_qty = lvl.total_qty;
            if (first_msg != nullptr && !first_msg_seeded &&
                first_msg->type == LobsterEventType::Submission &&
                first_msg->side == side &&
                first_msg->price_ticks == lvl.price_ticks &&
                first_msg->size <= premarket_qty) {
                premarket_qty -= first_msg->size;
                if (premarket_qty > 0) {
                    const OrderId syn_id = next_synthetic_id_++;
                    book_.seed_resting_order(syn_id, side, lvl.price_ticks, premarket_qty, 0);
                    premarket_orders_[SidePriceKey{side, lvl.price_ticks}] = syn_id;
                }
                book_.seed_resting_order(first_msg->order_id, side, lvl.price_ticks,
                                         first_msg->size, first_msg->timestamp_ns);
                first_msg_seeded = true;
            } else if (premarket_qty > 0) {
                const OrderId syn_id = next_synthetic_id_++;
                book_.seed_resting_order(syn_id, side, lvl.price_ticks, premarket_qty, 0);
                premarket_orders_[SidePriceKey{side, lvl.price_ticks}] = syn_id;
            }
        }
    };

    seed_side(Side::Bid, initial_row.bids);
    seed_side(Side::Ask, initial_row.asks);
}

bool LobsterReplayer::reduce_premarket_level(Side side, PriceTicks price, Qty qty) {
    auto it = premarket_orders_.find(SidePriceKey{side, price});
    if (it == premarket_orders_.end()) {
        return false;
    }
    const OrderId syn_id = it->second;
    const Order* existing = book_.find_order(syn_id);
    if (existing == nullptr) {
        premarket_orders_.erase(it);
        return false;
    }
    const bool ok = book_.reduce(syn_id, qty);
    if (book_.find_order(syn_id) == nullptr) {
        premarket_orders_.erase(it);
    }
    if (ok) {
        ++premarket_adjustments_;
    }
    return ok;
}

void LobsterReplayer::apply_message(const LobsterMessage& msg,
                                    std::vector<Trade>* trades_out) {
    switch (msg.type) {
        case LobsterEventType::Submission: {
            book_.add_limit(msg.order_id, msg.side, msg.price_ticks, msg.size,
                            msg.timestamp_ns, trades_out);
            break;
        }
        case LobsterEventType::PartialCancel: {
            if (!book_.reduce(msg.order_id, msg.size)) {
                reduce_premarket_level(msg.side, msg.price_ticks, msg.size);
            }
            break;
        }
        case LobsterEventType::Deletion: {
            if (!book_.cancel(msg.order_id)) {
                reduce_premarket_level(msg.side, msg.price_ticks, msg.size);
            }
            break;
        }
        case LobsterEventType::VisibleExecution: {
            if (!book_.execute_resting(msg.order_id, msg.size, msg.timestamp_ns, trades_out)) {
                // Pre-market resting order executed; record trade and reduce synthetic level.
                if (reduce_premarket_level(msg.side, msg.price_ticks, msg.size) &&
                    trades_out != nullptr) {
                    trades_out->push_back(Trade{
                        msg.order_id,
                        0,
                        msg.price_ticks,
                        msg.size,
                        msg.timestamp_ns,
                        opposite_side(msg.side),
                    });
                }
            }
            break;
        }
        case LobsterEventType::HiddenExecution:
        case LobsterEventType::CrossTrade:
        case LobsterEventType::TradingHalt:
        default:
            break;
    }
}

void LobsterReplayer::sync_truncation_boundary(const LobsterBookRow& ref_row,
                                               size_t max_levels) {
    if (max_levels < 2) {
        return;
    }

    // 1. Evict levels that fell strictly beyond LOBSTER's `max_levels` truncation boundary.
    std::vector<LevelSnapshot> lvls;
    lvls.reserve(max_levels + 8);

    if (ref_row.bids.size() >= max_levels) {
        const PriceTicks cutoff = ref_row.bids[max_levels - 1].price_ticks;
        book_.top_levels(Side::Bid, max_levels + 8, lvls);
        for (const auto& l : lvls) {
            if (l.price_ticks < cutoff) {
                book_.cancel_price_level(Side::Bid, l.price_ticks);
                premarket_orders_.erase(SidePriceKey{Side::Bid, l.price_ticks});
            }
        }
    }
    if (ref_row.asks.size() >= max_levels) {
        const PriceTicks cutoff = ref_row.asks[max_levels - 1].price_ticks;
        book_.top_levels(Side::Ask, max_levels + 8, lvls);
        for (const auto& l : lvls) {
            if (l.price_ticks > cutoff) {
                book_.cancel_price_level(Side::Ask, l.price_ticks);
                premarket_orders_.erase(SidePriceKey{Side::Ask, l.price_ticks});
            }
        }
    }

    // 2. Seed pre-market levels newly uncovered at depth ranks 1..max_levels-1 (NEVER rank 0 / TOB).
    for (size_t k = 1; k < ref_row.bids.size() && k < max_levels; ++k) {
        const auto& lvl = ref_row.bids[k];
        if (lvl.total_qty > 0 && book_.volume_at_price(Side::Bid, lvl.price_ticks) == 0) {
            const OrderId syn_id = next_synthetic_id_++;
            book_.seed_resting_order(syn_id, Side::Bid, lvl.price_ticks, lvl.total_qty, 0);
            premarket_orders_[SidePriceKey{Side::Bid, lvl.price_ticks}] = syn_id;
        }
    }
    for (size_t k = 1; k < ref_row.asks.size() && k < max_levels; ++k) {
        const auto& lvl = ref_row.asks[k];
        if (lvl.total_qty > 0 && book_.volume_at_price(Side::Ask, lvl.price_ticks) == 0) {
            const OrderId syn_id = next_synthetic_id_++;
            book_.seed_resting_order(syn_id, Side::Ask, lvl.price_ticks, lvl.total_qty, 0);
            premarket_orders_[SidePriceKey{Side::Ask, lvl.price_ticks}] = syn_id;
        }
    }
}

ReplayVerificationStats LobsterReplayer::replay_and_verify(
    const std::vector<LobsterMessage>& messages,
    const std::vector<LobsterBookRow>& snapshots,
    size_t max_levels) {
    ReplayVerificationStats stats{};
    const size_t n = std::min(messages.size(), snapshots.size());
    stats.total_messages = n;
    if (n == 0) {
        return stats;
    }

    seed_initial_snapshot(snapshots[0], &messages[0]);

    for (size_t i = 1; i < n; ++i) {
        const auto& msg = messages[i];
        if (msg.type == LobsterEventType::HiddenExecution) {
            ++stats.hidden_executions;
        } else if (msg.type == LobsterEventType::VisibleExecution) {
            ++stats.visible_executions;
        }

        apply_message(msg);

        // Verify Top-of-Book (Level 1) BEFORE any truncation-boundary maintenance!
        const TopOfBook tob = book_.top_of_book();
        const auto& ref = snapshots[i];
        if (!ref.bids.empty() && !ref.asks.empty()) {
            ++stats.checked_snapshots;

            const bool bid_p_ok = tob.has_bid() && tob.best_bid == ref.bids[0].price_ticks;
            const bool ask_p_ok = tob.has_ask() && tob.best_ask == ref.asks[0].price_ticks;
            const bool bid_q_ok = bid_p_ok && tob.best_bid_qty == ref.bids[0].total_qty;
            const bool ask_q_ok = ask_p_ok && tob.best_ask_qty == ref.asks[0].total_qty;

            if (bid_p_ok && ask_p_ok) {
                ++stats.tob_price_matches;
                if (bid_q_ok && ask_q_ok) {
                    ++stats.tob_exact_matches;
                } else {
                    ++stats.tob_mismatches;
                }
            } else {
                ++stats.tob_mismatches;
            }
        }

        // Maintain L2..L{max_levels} truncation boundary after TOB verification.
        sync_truncation_boundary(ref, max_levels);
    }

    stats.premarket_adjustments = premarket_adjustments_;
    return stats;
}

}  // namespace lob
