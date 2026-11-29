#include "slipstream/codec.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <type_traits>

namespace slipstream {
namespace {

std::size_t body_size(std::uint8_t type) {
    switch (type) {
        case 1:  return 44;
        case 2:  return 41;
        case 3:  return 8;
        case 4:  return 9;
        case 10: return 50;
        case 11: return 30;
        default: throw ProtocolError("unknown message type");
    }
}

struct Writer {
    std::span<std::byte> bytes;
    std::size_t pos{};

    template <typename T>
    void integer(T value) {
        using U = std::make_unsigned_t<T>;

        const auto bits = std::bit_cast<U>(value);

        for (std::size_t i = 0; i < sizeof(T); ++i) {
            bytes[pos++] = std::byte((bits >> (8 * i)) & 0xff);
        }
    }

    void character(char value) {
        integer(static_cast<std::uint8_t>(value));
    }

    void symbol(const std::string& value) {
        if (value.empty() || value.size() > 12) {
            throw ProtocolError("symbol must contain 1..12 ASCII characters");
        }

        for (const unsigned char c : value) {
            if (c < 0x21 || c > 0x7e) {
                throw ProtocolError("invalid symbol character");
            }
        }

        for (std::size_t i = 0; i < 12; ++i) {
            character(i < value.size() ? value[i] : '\0');
        }
    }
};

struct Reader {
    std::span<const std::byte> bytes;
    std::size_t pos{};

    template <typename T>
    T integer() {
        using U = std::make_unsigned_t<T>;

        U bits{};

        for (std::size_t i = 0; i < sizeof(T); ++i) {
            const auto byte = std::to_integer<unsigned char>(bytes[pos++]);
            bits |= static_cast<U>(byte) << (8 * i);
        }

        return std::bit_cast<T>(bits);
    }

    char character() {
        return static_cast<char>(integer<std::uint8_t>());
    }

    std::string symbol() {
        std::string result;
        bool padding = false;

        for (std::size_t i = 0; i < 12; ++i) {
            const auto c = integer<std::uint8_t>();

            if (c == 0) {
                padding = true;
                continue;
            }

            if (padding || c < 0x21 || c > 0x7e) {
                throw ProtocolError("invalid symbol padding/ASCII");
            }

            result.push_back(static_cast<char>(c));
        }

        if (result.empty()) {
            throw ProtocolError("empty symbol");
        }

        return result;
    }
};

void validate(const Message& message) {
    std::visit([](const auto& m) {
        using T = std::decay_t<decltype(m)>;

        if constexpr (std::is_same_v<T, Trade>) {
            if (m.aggressor != 'B' &&
                m.aggressor != 'S' &&
                m.aggressor != '?') {
                throw ProtocolError("invalid aggressor");
            }
        } else if constexpr (std::is_same_v<T, SessionControl>) {
            if (m.state > 2) {
                throw ProtocolError("invalid session state");
            }
        } else if constexpr (std::is_same_v<T, NewOrder>) {
            if ((m.status != 'A' && m.status != 'R') ||
                (m.side != 'B' && m.side != 'S')) {
                throw ProtocolError("invalid order status/side");
            }
        } else if constexpr (std::is_same_v<T, ExecReport>) {
            if (m.status > 3 || m.reason_code > 4) {
                throw ProtocolError("invalid execution status/reason");
            }
        }
    }, message);
}

std::size_t validate_header(std::span<const std::byte> header) {
    Reader reader{header};

    const auto length = reader.integer<std::uint16_t>();
    const auto type = reader.integer<std::uint8_t>();
    const auto version = reader.integer<std::uint8_t>();

    if (version != 1) {
        throw ProtocolError("unsupported protocol version");
    }

    if (length != body_size(type)) {
        throw ProtocolError("body length disagrees with message type");
    }

    return header_size + length;
}

}

std::uint8_t message_type(const Message& message) {
    constexpr std::array<std::uint8_t, 6> types{1, 2, 3, 4, 10, 11};

    return types[message.index()];
}

std::size_t encoded_size(const Message& message) {
    return header_size + body_size(message_type(message));
}

std::size_t encode(const Message& message, std::span<std::byte> output) {
    const auto size = encoded_size(message);

    if (output.size() < size) {
        throw ProtocolError("encoder output buffer too small");
    }

    validate(message);

    Writer writer{output};

    writer.integer(static_cast<std::uint16_t>(size - header_size));
    writer.integer(message_type(message));
    writer.integer(std::uint8_t{1});

    std::visit([&writer](const auto& m) {
        using T = std::decay_t<decltype(m)>;

        if constexpr (std::is_same_v<T, Quote>) {
            writer.symbol(m.symbol);
            writer.integer(m.ts_ns);
            writer.integer(m.bid_qty);
            writer.integer(m.bid_px);
            writer.integer(m.ask_qty);
            writer.integer(m.ask_px);

        } else if constexpr (std::is_same_v<T, Trade>) {
            writer.symbol(m.symbol);
            writer.integer(m.ts_ns);
            writer.integer(m.qty);
            writer.integer(m.px);
            writer.character(m.aggressor);
            writer.integer(m.id);

        } else if constexpr (std::is_same_v<T, Heartbeat>) {
            writer.integer(m.ts_ns);

        } else if constexpr (std::is_same_v<T, SessionControl>) {
            writer.integer(m.ts_ns);
            writer.integer(m.state);

        } else if constexpr (std::is_same_v<T, NewOrder>) {
            writer.integer(m.client_order_id);
            writer.symbol(m.symbol);
            writer.character(m.status);
            writer.integer(m.ts_ns);
            writer.integer(m.trade_id);
            writer.character(m.side);
            writer.integer(m.qty);
            writer.integer(m.limit_px);

        } else if constexpr (std::is_same_v<T, ExecReport>) {
            writer.integer(m.client_order_id);
            writer.integer(m.ts_ns);
            writer.integer(m.status);
            writer.integer(m.filled_qty);
            writer.integer(m.avg_px);
            writer.integer(m.reason_code);
        }
    }, message);

    return writer.pos;
}

Message decode(std::span<const std::byte> frame) {
    if (frame.size() < header_size) {
        throw ProtocolError("incomplete frame header");
    }

    if (frame.size() != validate_header(frame.first(header_size))) {
        throw ProtocolError("incomplete or extra frame bytes");
    }

    Reader reader{frame, header_size};
    Message result;

    const auto type = std::to_integer<std::uint8_t>(frame[2]);

    switch (type) {
        case 1: {
            Quote m;

            m.symbol  = reader.symbol();
            m.ts_ns   = reader.integer<std::uint64_t>();
            m.bid_qty = reader.integer<std::uint32_t>();
            m.bid_px  = reader.integer<std::int64_t>();
            m.ask_qty = reader.integer<std::uint32_t>();
            m.ask_px  = reader.integer<std::int64_t>();

            result = m;
            break;
        }

        case 2: {
            Trade m;

            m.symbol    = reader.symbol();
            m.ts_ns     = reader.integer<std::uint64_t>();
            m.qty       = reader.integer<std::uint32_t>();
            m.px        = reader.integer<std::int64_t>();
            m.aggressor = reader.character();
            m.id        = reader.integer<std::int64_t>();

            result = m;
            break;
        }

        case 3: {
            result = Heartbeat{
                reader.integer<std::uint64_t>()
            };

            break;
        }

        case 4: {
            SessionControl m;

            m.ts_ns = reader.integer<std::uint64_t>();
            m.state = reader.integer<std::uint8_t>();

            result = m;
            break;
        }

        case 10: {
            NewOrder m;

            m.client_order_id = reader.integer<std::uint64_t>();
            m.symbol          = reader.symbol();
            m.status          = reader.character();
            m.ts_ns           = reader.integer<std::uint64_t>();
            m.trade_id        = reader.integer<std::int64_t>();
            m.side            = reader.character();
            m.qty             = reader.integer<std::uint32_t>();
            m.limit_px        = reader.integer<std::int64_t>();

            result = m;
            break;
        }

        case 11: {
            ExecReport m;

            m.client_order_id = reader.integer<std::uint64_t>();
            m.ts_ns           = reader.integer<std::uint64_t>();
            m.status          = reader.integer<std::uint8_t>();
            m.filled_qty      = reader.integer<std::uint32_t>();
            m.avg_px          = reader.integer<std::int64_t>();
            m.reason_code     = reader.integer<std::uint8_t>();

            result = m;
            break;
        }

        default:
            throw ProtocolError("unknown message type");
    }

    validate(result);

    return result;
}

void StreamDecoder::feed(
    std::span<const std::byte> chunk,
    const Handler& on_message
) {
    if (failed_) {
        throw ProtocolError("decoder failed; create a new decoder for a new stream");
    }

    while (!chunk.empty()) {
        const auto count = std::min(target_ - used_, chunk.size());

        std::copy_n(
            chunk.begin(),
            count,
            buffer_.begin() + static_cast<std::ptrdiff_t>(used_)
        );

        used_ += count;
        chunk = chunk.subspan(count);

        try {
            if (used_ == header_size && target_ == header_size) {
                target_ = validate_header(
                    std::span(buffer_).first(header_size)
                );
            }

            if (used_ != target_) {
                continue;
            }

            const auto message = decode(
                std::span(buffer_).first(used_)
            );

            used_ = 0;
            target_ = header_size;

            on_message(message);

        } catch (...) {
            failed_ = true;
            throw;
        }
    }
}

void StreamDecoder::finish() const {
    if (failed_) {
        throw ProtocolError("decoder failed");
    }

    if (used_ != 0) {
        throw ProtocolError("EOF inside a frame");
    }
}

}