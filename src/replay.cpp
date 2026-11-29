#include "slipstream/replay.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <variant>

namespace slipstream {

ReplayClock wall_clock() {
    return {
        [] {
            return ReplayClock::Clock::now();
        },
        [](auto deadline) {
            std::this_thread::sleep_until(deadline);
        }
    };
}

std::size_t replay(
    const CsvData& data,
    const ReplayOptions& options,
    ReplayClock clock,
    const ByteSink& sink
) {
    using Clock = ReplayClock::Clock;

    const auto start = clock.now();

    std::array<std::byte, max_frame_size> frame{};

    std::size_t sent{};
    std::uint64_t previous_timestamp = data.origin_ns;

    for (const auto& row : data.rows) {
        const auto current_timestamp = timestamp(row);

        if (current_timestamp < previous_timestamp) {
            throw std::runtime_error(
                "replay timestamps must be nondecreasing and at least origin"
            );
        }

        previous_timestamp = current_timestamp;

        const bool selected = std::visit([&options](const auto& message) {
            using T = std::decay_t<decltype(message)>;

            if constexpr (std::is_same_v<T, Quote> ||
                          std::is_same_v<T, Trade>) {
                const bool feed_matches =
                    std::is_same_v<T, Quote> ==
                    (options.feed == Feed::quotes);

                const bool symbol_matches =
                    !options.symbol || message.symbol == *options.symbol;

                return feed_matches && symbol_matches;
            }

            return false;
        }, row);

        if (!selected) {
            continue;
        }

        const auto offset = current_timestamp - data.origin_ns;

        constexpr auto max_offset = static_cast<std::uint64_t>(
            std::numeric_limits<std::int64_t>::max()
        );

        if (offset > max_offset) {
            throw std::runtime_error(
                "replay duration exceeds clock range"
            );
        }

        const auto delay = std::chrono::duration_cast<Clock::duration>(
            std::chrono::nanoseconds{
                static_cast<std::int64_t>(offset)
            }
        );

        if (start.time_since_epoch() > Clock::duration::max() - delay) {
            throw std::runtime_error("replay deadline overflow");
        }

        clock.wait_until(start + delay);

        const auto bytes_written = encode(row, frame);

        sink(std::span(frame).first(bytes_written));

        ++sent;
    }

    return sent;
}

void OeReceiver::receive(
    std::span<const std::byte> bytes,
    const StreamDecoder::Handler& handler
) {
    decoder_.feed(bytes, [&handler](const Message& message) {
        if (!std::holds_alternative<NewOrder>(message) &&
            !std::holds_alternative<ExecReport>(message)) {
            throw ProtocolError(
                "OE receive path expects NewOrder or ExecReport"
            );
        }

        handler(message);
    });
}

}