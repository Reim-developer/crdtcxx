#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <variant>
#include <vector>

namespace crdt {

// A counter value. Distinct from a plain int64 so a counter is never
// confused with an integer in the visible tree.
struct counter_value {
    std::int64_t value = 0;
    bool operator==(const counter_value&) const = default;
};

// A JSON-like value: the visible contents of one tree node. `value` is
// a plain data type; inspect it with std::get/std::get_if on `data`.
struct value {
    using list = std::vector<value>;
    using map = std::map<std::string, value>;
    using storage = std::variant<std::monostate, bool, std::int64_t, double,
                                 std::string, counter_value, map, list>;

    enum class kind { null, boolean, integer, real, string, counter, map, list };

    storage data;

    value() = default;  // null
    value(std::nullptr_t) {}
    value(bool b) : data(b) {}
    value(int i) : data(static_cast<std::int64_t>(i)) {}
    value(std::int64_t i) : data(i) {}
    value(float f) : data(static_cast<double>(f)) {}
    value(double d) : data(d) {}
    value(const char* s) : data(std::string(s)) {}
    value(std::string s) : data(std::move(s)) {}
    value(counter_value c) : data(c) {}
    value(map m) : data(std::move(m)) {}
    value(list l) : data(std::move(l)) {}

    static value null_value() { return value{}; }
    static value counter(std::int64_t v) { return value{counter_value{v}}; }

    kind type() const noexcept {
        switch (data.index()) {
            case 0: return kind::null;
            case 1: return kind::boolean;
            case 2: return kind::integer;
            case 3: return kind::real;
            case 4: return kind::string;
            case 5: return kind::counter;
            case 6: return kind::map;
            default: return kind::list;
        }
    }

    // True for null/boolean/integer/real/string: the kinds a put/insert
    // op may carry. Containers and counters need their own ops.
    bool is_scalar() const noexcept {
        const kind k = type();
        return k == kind::null || k == kind::boolean || k == kind::integer ||
               k == kind::real || k == kind::string;
    }

    // Data equality: two reals compare equal when both are
    // NaN (a NaN read back from a peer is the same datum,
    // not a different one), so equality is total — every
    // value equals itself, NaN included.
    bool operator==(const value& other) const {
        if (data.index() != other.data.index()) return false;
        if (const double* a = std::get_if<double>(&data)) {
            const double b = std::get<double>(other.data);
            return *a == b || (*a != *a && b != b);
        }
        return data == other.data;
    }
};

}  // namespace crdt
