#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "lob/order_book.hpp"
#include "lob/types.hpp"

namespace lob {

enum class LobsterEventType : uint8_t {
    Submission = 1,
    PartialCancel = 2,
    Deletion = 3,
    VisibleExecution = 4,
    HiddenExecution = 5,
    CrossTrade = 6,
    TradingHalt = 7,
};

struct LobsterMessage {
    Timestamp timestamp_ns{0};
    double time_sec{0.0};
    LobsterEventType type{LobsterEventType::Submission};
    OrderId order_id{0};
    Qty size{0};
    PriceTicks price_ticks{0};
    Side side{Side::Bid};
};

struct LobsterBookRow {
    std::vector<LevelSnapshot> asks;
    std::vector<LevelSnapshot> bids;
};

struct ReplayVerificationStats {
    size_t total_messages{0};
    size_t checked_snapshots{0};
    size_t tob_price_matches{0};
    size_t tob_exact_matches{0};  // Best bid/ask price AND size match simultaneously
    size_t tob_mismatches{0};
    size_t hidden_executions{0};
    size_t visible_executions{0};
    size_t premarket_adjustments{0};

    [[nodiscard]] double tob_price_accuracy() const noexcept {
        return checked_snapshots == 0
                   ? 0.0
                   : (100.0 * static_cast<double>(tob_price_matches) /
                      static_cast<double>(checked_snapshots));
    }

    [[nodiscard]] double tob_exact_accuracy() const noexcept {
        return checked_snapshots == 0
                   ? 0.0
                   : (100.0 * static_cast<double>(tob_exact_matches) /
                      static_cast<double>(checked_snapshots));
    }
};

// Lightweight, allocation-minimal LOBSTER CSV parser.
class LobsterParser {
public:
    static bool parse_message_line(std::string_view line, LobsterMessage& out) noexcept;
    static bool parse_orderbook_line(std::string_view line,
                                     size_t levels,
                                     LobsterBookRow& out);

    static std::vector<LobsterMessage> load_messages(const std::string& path,
                                                     size_t max_rows = 0);
    static std::vector<LobsterBookRow> load_orderbook(const std::string& path,
                                                      size_t levels,
                                                      size_t max_rows = 0);
};

// Replays a LOBSTER Level 3 message stream into an OrderBook while cleanly tracking
// pre-market resting orders seeded from the initial reference snapshot.
class LobsterReplayer {
public:
    explicit LobsterReplayer(OrderBook& book);

    // Seeds the book from the initial orderbook row (state after messages[0]).
    // If `first_msg` is provided and is a Submission reflected in `initial_row`,
    // registers its real OrderId so future cancels/executions match by ID.
    void seed_initial_snapshot(const LobsterBookRow& initial_row,
                               const LobsterMessage* first_msg = nullptr);

    // Applies a single LOBSTER message to the OrderBook.
    void apply_message(const LobsterMessage& msg,
                       std::vector<Trade>* trades_out = nullptr);

    // Maintains the LOBSTER K-level truncation horizon (ranks 1..K-1 only; NEVER touches
    // Top-of-Book rank 0): evicts orders pushed strictly beyond rank K (whose future cancels
    // are omitted from LOBSTER *_message_K.csv) and seeds pre-market levels uncovered at rank 2..K.
    void sync_truncation_boundary(const LobsterBookRow& ref_row, size_t max_levels);

    // Replays messages[1..N-1] and compares top-of-book against orderbook[1..N-1].
    ReplayVerificationStats replay_and_verify(const std::vector<LobsterMessage>& messages,
                                              const std::vector<LobsterBookRow>& snapshots,
                                              size_t max_levels = 10);

    [[nodiscard]] size_t premarket_adjustments() const noexcept {
        return premarket_adjustments_;
    }

private:
    static constexpr OrderId kSyntheticBaseId = (1ULL << 62);

    struct SidePriceKey {
        Side side;
        PriceTicks price;
        bool operator==(const SidePriceKey& o) const noexcept {
            return side == o.side && price == o.price;
        }
    };

    struct SidePriceHash {
        size_t operator()(const SidePriceKey& k) const noexcept {
            const uint64_t h = static_cast<uint64_t>(k.price) * 0x9e3779b97f4a7c15ULL ^
                               static_cast<uint64_t>(k.side);
            return static_cast<size_t>(h ^ (h >> 32));
        }
    };

    bool reduce_premarket_level(Side side, PriceTicks price, Qty qty);

    OrderBook& book_;
    OrderId next_synthetic_id_{kSyntheticBaseId};
    std::unordered_map<SidePriceKey, OrderId, SidePriceHash> premarket_orders_;
    size_t premarket_adjustments_{0};
};

}  // namespace lob
