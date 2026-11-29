#include "slipstream/csv.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <istream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace slipstream {
namespace {

constexpr std::size_t max_symbol_length = 12;
constexpr std::size_t price_precision = 4;
constexpr std::size_t timestamp_precision = 9;

constexpr std::uint64_t ns_per_second = 1'000'000'000;
constexpr std::uint64_t ns_per_day = 86'400'000'000'000;

std::string_view trim(std::string_view text) {
    const auto begin = text.find_first_not_of(" \t\r\n");

    if (begin == std::string_view::npos) {
        return {};
    }

    const auto end = text.find_last_not_of(" \t\r\n");

    return text.substr(begin, end - begin + 1);
}

template <typename T>
T number(std::string_view text) {
    text = trim(text);

    if (text.empty()) {
        throw std::runtime_error("empty integer");
    }

    T result{};

    const auto* begin = text.data();
    const auto* end = begin + text.size();

    const auto [ptr, error] = std::from_chars(begin, end, result);

    if (error != std::errc{} || ptr != end) {
        throw std::runtime_error(
            "invalid integer: " + std::string(text)
        );
    }

    return result;
}

std::vector<std::string_view> split(std::string_view line) {
    if (line.find('"') != std::string_view::npos) {
        throw std::runtime_error(
            "quoted CSV fields are not supported"
        );
    }

    std::vector<std::string_view> fields;

    while (true) {
        const auto comma = line.find(',');

        fields.push_back(trim(line.substr(0, comma)));

        if (comma == std::string_view::npos) {
            return fields;
        }

        line.remove_prefix(comma + 1);
    }
}

void check_symbol(std::string_view symbol) {
    const bool invalid_character = std::any_of(
        symbol.begin(),
        symbol.end(),
        [](unsigned char c) {
            return c < 0x21 || c > 0x7e;
        }
    );

    if (symbol.empty() ||
        symbol.size() > max_symbol_length ||
        invalid_character) {
        throw std::runtime_error(
            "symbol must contain 1..12 printable ASCII characters"
        );
    }
}

}

std::int64_t parse_price(std::string_view text) {
    text = trim(text);

    if (text.empty()) {
        throw std::runtime_error("empty price");
    }

    const bool negative = text.front() == '-';

    if (negative || text.front() == '+') {
        text.remove_prefix(1);
    }

    const auto dot = text.find('.');
    const auto whole = text.substr(0, dot);

    const auto fraction = dot == std::string_view::npos
        ? std::string_view{}
        : text.substr(dot + 1);

    if (whole.empty() ||
        fraction.size() > price_precision ||
        (dot != std::string_view::npos && fraction.empty())) {
        throw std::runtime_error(
            "price requires an integer part and at most four decimal places"
        );
    }

    const auto limit =
        static_cast<std::uint64_t>(
            std::numeric_limits<std::int64_t>::max()
        ) + (negative ? 1u : 0u);

    std::uint64_t magnitude{};

    auto append_digit = [&](char c) {
        if (c < '0' || c > '9') {
            throw std::runtime_error("invalid or overflowing price");
        }

        const auto digit = static_cast<unsigned>(c - '0');

        if (magnitude > (limit - digit) / 10) {
            throw std::runtime_error("invalid or overflowing price");
        }

        magnitude = magnitude * 10 + digit;
    };

    for (const char c : whole) {
        append_digit(c);
    }

    for (const char c : fraction) {
        append_digit(c);
    }

    for (std::size_t i = fraction.size(); i < price_precision; ++i) {
        append_digit('0');
    }

    if (negative && magnitude == limit) {
        return std::numeric_limits<std::int64_t>::min();
    }

    const auto price = static_cast<std::int64_t>(magnitude);

    return negative ? -price : price;
}

std::uint64_t parse_timestamp(
    std::string_view text,
    std::optional<std::uint64_t> midnight_ns
) {
    text = trim(text);

    if (text.find(':') == std::string_view::npos) {
        return number<std::uint64_t>(text);
    }

    if (!midnight_ns) {
        throw std::runtime_error(
            "time-of-day timestamps require --date YYYY-MM-DD (UTC)"
        );
    }

    if (text.size() < 8 ||
        text[2] != ':' ||
        text[5] != ':' ||
        (text.size() > 8 && text[8] != '.')) {
        throw std::runtime_error("expected HH:MM:SS[.fraction]");
    }

    const auto hours   = number<unsigned>(text.substr(0, 2));
    const auto minutes = number<unsigned>(text.substr(3, 2));
    const auto seconds = number<unsigned>(text.substr(6, 2));

    if (hours > 23 || minutes > 59 || seconds > 59) {
        throw std::runtime_error("time-of-day out of range");
    }

    std::uint64_t fraction{};

    if (text.size() > 8) {
        const auto digits = text.substr(9);

        if (digits.empty() || digits.size() > timestamp_precision) {
            throw std::runtime_error(
                "timestamp fraction requires 1..9 digits"
            );
        }

        fraction = number<std::uint64_t>(digits);

        for (std::size_t i = digits.size(); i < timestamp_precision; ++i) {
            fraction *= 10;
        }
    }

    const auto total_seconds =
        static_cast<std::uint64_t>(hours) * 3600 +
        minutes * 60 +
        seconds;

    const auto offset = total_seconds * ns_per_second + fraction;

    if (*midnight_ns > std::numeric_limits<std::uint64_t>::max() - offset) {
        throw std::runtime_error("timestamp overflow");
    }

    return *midnight_ns + offset;
}

std::uint64_t parse_date_midnight(std::string_view date) {
    using namespace std::chrono;

    if (date.size() != 10 || date[4] != '-' || date[7] != '-') {
        throw std::runtime_error("expected date YYYY-MM-DD");
    }

    const year_month_day calendar_date{
        year{number<int>(date.substr(0, 4))},
        month{number<unsigned>(date.substr(5, 2))},
        day{number<unsigned>(date.substr(8, 2))}
    };

    if (!calendar_date.ok()) {
        throw std::runtime_error("invalid calendar date");
    }

    const auto days_since_epoch =
        sys_days{calendar_date}.time_since_epoch().count();

    constexpr auto max_days =
        std::numeric_limits<std::uint64_t>::max() / ns_per_day;

    if (days_since_epoch < 0 ||
        static_cast<std::uint64_t>(days_since_epoch) > max_days) {
        throw std::runtime_error(
            "date outside uint64 nanosecond epoch range"
        );
    }

    return static_cast<std::uint64_t>(days_since_epoch) * ns_per_day;
}

CsvData read_csv(
    std::istream& input,
    std::optional<std::uint64_t> midnight_ns
) {
    constexpr const char* required_columns[] = {
        "Timestamp",
        "Type",
        "Symbol",
        "BidPrice",
        "BidQty",
        "AskPrice",
        "AskQty",
        "Price",
        "Qty",
        "Aggressor"
    };

    std::string line;
    std::unordered_map<std::string, std::size_t> columns;

    CsvData result;

    std::size_t line_number{};
    std::int64_t trade_id{};

    while (std::getline(input, line)) {
        ++line_number;

        try {
            auto view = trim(line);

            if (view.starts_with("\xef\xbb\xbf")) {
                view.remove_prefix(3);
            }

            if (view.empty() || view.front() == '#') {
                continue;
            }

            if (columns.empty()) {
                if (!view.starts_with("Timestamp,")) {
                    continue;
                }

                const auto fields = split(view);

                for (std::size_t i = 0; i < fields.size(); ++i) {
                    if (!columns.emplace(std::string(fields[i]), i).second) {
                        throw std::runtime_error("duplicate column");
                    }
                }

                for (const auto* name : required_columns) {
                    if (!columns.contains(name)) {
                        throw std::runtime_error(
                            std::string("missing column: ") + name
                        );
                    }
                }

                continue;
            }

            const auto fields = split(view);

            if (fields.size() != columns.size()) {
                throw std::runtime_error("row has wrong column count");
            }

            const auto field = [&](const char* name) {
                return fields.at(columns.at(name));
            };

            const auto ts = parse_timestamp(
                field("Timestamp"),
                midnight_ns
            );

            if (!result.rows.empty() &&
                ts < timestamp(result.rows.back())) {
                throw std::runtime_error(
                    "timestamps must be nondecreasing"
                );
            }

            const auto symbol = field("Symbol");
            const auto type = field("Type");

            check_symbol(symbol);

            if (type == "Q") {
                result.rows.emplace_back(Quote{
                    std::string(symbol),
                    ts,
                    number<std::uint32_t>(field("BidQty")),
                    parse_price(field("BidPrice")),
                    number<std::uint32_t>(field("AskQty")),
                    parse_price(field("AskPrice"))
                });

            } else if (type == "T") {
                const auto aggressor_field = field("Aggressor");

                const char aggressor = aggressor_field.empty()
                    ? '?'
                    : (aggressor_field.size() == 1
                        ? aggressor_field.front()
                        : '\0');

                if (aggressor != 'B' &&
                    aggressor != 'S' &&
                    aggressor != '?') {
                    throw std::runtime_error("invalid aggressor");
                }

                if (trade_id == std::numeric_limits<std::int64_t>::max()) {
                    throw std::runtime_error("trade ID overflow");
                }

                result.rows.emplace_back(Trade{
                    std::string(symbol),
                    ts,
                    number<std::uint32_t>(field("Qty")),
                    parse_price(field("Price")),
                    aggressor,
                    ++trade_id
                });

            } else {
                throw std::runtime_error("unknown CSV row type");
            }

        } catch (const std::exception& error) {
            throw std::runtime_error(
                "CSV line " + std::to_string(line_number) +
                ": " + error.what()
            );
        }
    }

    if (input.bad()) {
        throw std::runtime_error("CSV read failed");
    }

    if (columns.empty()) {
        throw std::runtime_error("CSV header not found");
    }

    if (result.rows.empty()) {
        throw std::runtime_error("CSV contains no data rows");
    }

    result.origin_ns = timestamp(result.rows.front());

    return result;
}

}