#include <chrono>
#include <iomanip>
#include <iostream>
#include <string>

#include "lob/lobster_parser.hpp"
#include "lob/order_book.hpp"

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Usage: lob_replay <message_csv> <orderbook_csv> [levels=10]\n";
        return 1;
    }

    const std::string msg_path = argv[1];
    const std::string book_path = argv[2];
    const size_t levels = (argc >= 4) ? static_cast<size_t>(std::stoul(argv[3])) : 10;

    try {
        std::cout << "Loading LOBSTER messages from: " << msg_path << "\n";
        auto messages = lob::LobsterParser::load_messages(msg_path);
        std::cout << "Loading LOBSTER snapshots (" << levels << " levels) from: " << book_path
                  << "\n";
        auto snapshots = lob::LobsterParser::load_orderbook(book_path, levels);

        if (messages.empty() || snapshots.empty()) {
            std::cerr << "Error: Empty LOBSTER dataset.\n";
            return 1;
        }

        // Determine sensible ladder bounds from initial snapshot mid-price.
        lob::PriceTicks anchor = 0;
        if (!snapshots[0].bids.empty() && !snapshots[0].asks.empty()) {
            anchor = (snapshots[0].bids[0].price_ticks + snapshots[0].asks[0].price_ticks) / 2;
        }
        const lob::PriceTicks stride = 100;  // $0.01 in LOBSTER 1e-4 dollar units
        const size_t ladder_size = 65'536;   // Covers $655.36 around min_tick
        const lob::PriceTicks min_tick =
            std::max<lob::PriceTicks>(0, ((anchor / stride) - static_cast<lob::PriceTicks>(ladder_size / 2)) * stride);

        lob::OrderBookConfig cfg{};
        cfg.max_orders = 131'072;
        cfg.order_map_capacity = 262'144;
        cfg.ladder_min_tick = min_tick;
        cfg.ladder_size = ladder_size;
        cfg.ladder_tick_stride = stride;

        lob::OrderBook book(cfg);
        lob::LobsterReplayer replayer(book);

        const auto t0 = std::chrono::steady_clock::now();
        const auto stats = replayer.replay_and_verify(messages, snapshots, levels);
        const auto t1 = std::chrono::steady_clock::now();

        const double elapsed_ms =
            std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double msgs_per_sec =
            static_cast<double>(stats.total_messages) / (elapsed_ms * 1e-3);

        std::cout << std::fixed << std::setprecision(4);
        std::cout << "\n=== LOBSTER Replay Verification Summary ===\n";
        std::cout << "Total messages replayed  : " << stats.total_messages << "\n";
        std::cout << "Snapshots verified       : " << stats.checked_snapshots << "\n";
        std::cout << "TOB price match          : " << stats.tob_price_matches << " ("
                  << stats.tob_price_accuracy() << "%)\n";
        std::cout << "TOB exact (px+qty) match : " << stats.tob_exact_matches << " ("
                  << stats.tob_exact_accuracy() << "%)\n";
        std::cout << "TOB mismatches           : " << stats.tob_mismatches << "\n";
        std::cout << "Visible executions       : " << stats.visible_executions << "\n";
        std::cout << "Hidden executions        : " << stats.hidden_executions << "\n";
        std::cout << "Pre-market adjustments   : " << stats.premarket_adjustments << "\n";
        std::cout << "Peak active orders       : " << book.slab_peak_in_use() << "\n";
        std::cout << "Book invariants valid    : "
                  << (book.validate_invariants() ? "YES" : "NO") << "\n";
        std::cout << std::setprecision(2);
        std::cout << "Wall-clock time          : " << elapsed_ms << " ms ("
                  << (msgs_per_sec / 1e6) << " M msgs/sec)\n";

        return book.validate_invariants() ? 0 : 2;
    } catch (const std::exception& ex) {
        std::cerr << "Error: " << ex.what() << "\n";
        return 1;
    }
}
