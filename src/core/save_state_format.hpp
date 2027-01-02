#pragma once
// save_state_format.hpp — the archives of a save state
// (doc/design/save-states.md, "How to add a device").
//
// A device's state is one function, its field list, next to the device:
//
//   template<class Ar> void state(Ar& ar, I8254Channel& c) { ar(c.mode, c.cr, c.ce, c.out, c.st); }
//
// The same function saves (Writer), loads (Reader), checks a file without
// changing anything (Reader in dry mode) and hashes (Hasher, the idle
// checks), so saving and loading cannot drift apart.  The archives handle
// every field type in one place: integers, bool (one byte, 0 or 1 on
// load), enums (their underlying type), float/double (their bits), C
// arrays, std::array, std::vector, std::deque and std::string (a u32 count
// first), std::map, std::set and their unordered kinds (a u32 count, then
// the entries in key order, also an unordered one's: a file does not
// depend on the host's hashing; a load refuses keys out of order),
// save_state::slice (part of an array) and nested structs, which need a
// state() of their own (found by argument-dependent lookup, so it lives in
// the struct's namespace).  Host-only members (pointers, caches, threads)
// are left out of the list.  Integers are little-endian, fixed width:
// a file does not depend on the host's layout or padding.
//
// Machine-independent: no Xbox types here.  The sections, the file and the
// key are systems/microsoft/xbox/save_state.cpp.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace save_state {

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return uint32_t(uint8_t(a)) | uint32_t(uint8_t(b)) << 8 | uint32_t(uint8_t(c)) << 16 | uint32_t(uint8_t(d)) << 24;
}
inline std::string fourcc_name(uint32_t id) {
    std::string s(4, ' ');
    for (int i = 0; i < 4; ++i) {
        const char c = char(id >> (8 * i));
        s[size_t(i)] = c >= 0x20 && c < 0x7F ? c : '?';
    }
    return s;
}

// Elements [from, to) of an array: ar(slice(regs, 0, 4), slice(regs, 5, 64)).
template<class T> struct Slice { T* p; size_t n; };
template<class T, size_t N> Slice<T> slice(T (&a)[N], size_t from, size_t to) {
    return {a + (from < N ? from : N), (to <= N && to > from) ? to - from : 0};
}

namespace detail {
template<class T> struct is_std_array : std::false_type {};
template<class T, size_t N> struct is_std_array<std::array<T, N>> : std::true_type {};
template<class T> struct is_vector : std::false_type {};
template<class T, class A> struct is_vector<std::vector<T, A>> : std::true_type {};
template<class T, class A> struct is_vector<std::deque<T, A>> : std::true_type {};
// Keyed containers: `ordered` iterates in key order already.
template<class T> struct keyed { static constexpr bool value = false, ordered = false, map = false; };
template<class K, class V, class C, class A> struct keyed<std::map<K, V, C, A>> {
    static constexpr bool value = true, ordered = true, map = true;
};
template<class K, class V, class H, class E, class A> struct keyed<std::unordered_map<K, V, H, E, A>> {
    static constexpr bool value = true, ordered = false, map = true;
};
template<class K, class C, class A> struct keyed<std::set<K, C, A>> {
    static constexpr bool value = true, ordered = true, map = false;
};
template<class K, class H, class E, class A> struct keyed<std::unordered_set<K, H, E, A>> {
    static constexpr bool value = true, ordered = false, map = false;
};
template<class T> struct is_pair : std::false_type {};
template<class A, class B> struct is_pair<std::pair<A, B>> : std::true_type {};
template<class T> struct is_slice : std::false_type {};
template<class T> struct is_slice<Slice<T>> : std::true_type {};
template<class T> inline constexpr bool bytewise = std::is_same_v<T, uint8_t> || std::is_same_v<T, int8_t>;
}  // namespace detail

// Walks a field list for an archive `A` that provides scalar(uint64_t&,
// size), bytes(void*, size_t) and count(uint32_t&) — the one place that
// knows the field types.
template<class A> struct Archive {
    template<class... T> void operator()(T&&... v) { (field(v), ...); }

    // Fields that are locals of a state function (counts, indexes it checks
    // before it uses them): read also by a dry Reader.
    template<class... T> void local(T&... v) {
        if constexpr (A::loading) {
            A& a = static_cast<A&>(*this);
            const bool dry = a.set_dry(false);
            (field(v), ...);
            a.set_dry(dry);
        } else {
            (field(v), ...);
        }
    }

    template<class T> void field(T& v) {
        using U = std::remove_cv_t<T>;
        A& a = static_cast<A&>(*this);
        if constexpr (std::is_same_v<U, bool>) {
            uint64_t x = v ? 1 : 0;
            a.scalar(x, 1);
            if constexpr (A::loading) {
                if (x > 1) a.fail("a boolean holds " + std::to_string(x));
                else a.store(const_cast<U&>(v), U(x != 0));
            }
        } else if constexpr (std::is_enum_v<U>) {
            using B = std::underlying_type_t<U>;
            uint64_t x = uint64_t(B(v));
            a.scalar(x, sizeof(B));
            if constexpr (A::loading) a.store(const_cast<U&>(v), U(B(x)));
        } else if constexpr (std::is_integral_v<U>) {
            uint64_t x = uint64_t(std::make_unsigned_t<U>(v));
            a.scalar(x, sizeof(U));
            if constexpr (A::loading) a.store(const_cast<U&>(v), U(std::make_unsigned_t<U>(x)));
        } else if constexpr (std::is_floating_point_v<U>) {
            using I = std::conditional_t<sizeof(U) == 4, uint32_t, uint64_t>;
            I bits;
            std::memcpy(&bits, &v, sizeof bits);
            uint64_t x = bits;
            a.scalar(x, sizeof(U));
            if constexpr (A::loading) {
                bits = I(x);
                U f;
                std::memcpy(&f, &bits, sizeof f);
                a.store(const_cast<U&>(v), f);
            }
        } else if constexpr (std::is_array_v<U>) {
            using E = std::remove_all_extents_t<U>;
            if constexpr (detail::bytewise<E>) a.bytes(const_cast<void*>(static_cast<const void*>(&v)), sizeof(U));
            else for (auto& e : v) field(e);
        } else if constexpr (detail::is_std_array<U>::value) {
            for (auto& e : v) field(e);
        } else if constexpr (detail::is_pair<U>::value) {
            field(v.first);
            field(v.second);
        } else if constexpr (detail::is_slice<U>::value) {
            for (size_t i = 0; i < v.n; ++i) field(v.p[i]);
        } else if constexpr (detail::is_vector<U>::value || std::is_same_v<U, std::string>) {
            uint32_t n = uint32_t(v.size());
            a.count(n);
            if constexpr (A::loading) {
                if (!a.ok()) return;
                U tmp(n, typename U::value_type{});
                for (auto& e : tmp) field(e);
                a.store(const_cast<U&>(v), std::move(tmp));
            } else {
                for (auto& e : v) field(e);
            }
        } else if constexpr (detail::keyed<U>::value) {
            keyed_field(const_cast<U&>(v));
        } else {
            state(a, const_cast<U&>(v));   // a nested struct: its own state(), by ADL
        }
    }

private:
    // A map or set: its entries in key order.  A load reads them into a new
    // container (also in a dry pass, to check the order; an entry's state()
    // must change nothing beyond its fields) and stores it whole.
    template<class U> void keyed_field(U& v) {
        using K = typename U::key_type;
        A& a = static_cast<A&>(*this);
        uint32_t n = uint32_t(v.size());
        a.count(n);
        if constexpr (A::loading) {
            if (!a.ok()) return;
            U tmp;
            const bool dry = a.set_dry(false);
            K prev{};
            for (uint32_t i = 0; i < n && a.ok(); ++i) {
                K k{};
                field(k);
                if (i && !(prev < k)) a.fail("keys out of order or repeated");
                if constexpr (detail::keyed<U>::map) {
                    typename U::mapped_type m{};
                    field(m);
                    if (a.ok()) tmp.emplace(k, std::move(m));
                } else if (a.ok()) {
                    tmp.insert(k);
                }
                prev = std::move(k);
            }
            a.set_dry(dry);
            a.store(v, std::move(tmp));
        } else {
            std::vector<typename U::value_type*> es;
            es.reserve(v.size());
            for (auto& e : v) es.push_back(const_cast<typename U::value_type*>(&e));
            auto key = [](const typename U::value_type* e) -> const K& {
                if constexpr (detail::keyed<U>::map) return e->first;
                else return *e;
            };
            if constexpr (!detail::keyed<U>::ordered)
                std::sort(es.begin(), es.end(), [&](const auto* x, const auto* y) { return key(x) < key(y); });
            for (auto* e : es) {
                field(const_cast<K&>(key(e)));
                if constexpr (detail::keyed<U>::map) field(e->second);
            }
        }
    }
};

// Appends the fields to a byte vector.
class Writer : public Archive<Writer> {
public:
    static constexpr bool loading = false;
    explicit Writer(std::vector<uint8_t>& out) : out_(out) {}
    void scalar(uint64_t& x, size_t n) { for (size_t i = 0; i < n; ++i) out_.push_back(uint8_t(x >> (8 * i))); }
    void bytes(const void* p, size_t n) { out_.insert(out_.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); }
    void count(uint32_t& n) { uint64_t x = n; scalar(x, 4); }
    bool ok() const { return true; }
    bool stores() const { return false; }   // true only for a Reader that changes the machine
    template<class S> void check(bool, const S&) {}
    size_t size() const { return out_.size(); }
    // A section: {4cc id, version, u64 length} and what `body` writes.
    template<class F> void section(uint32_t id, uint32_t version, F&& body) {
        uint64_t i = id, v = version, len = 0;
        scalar(i, 4);
        scalar(v, 4);
        const size_t len_at = out_.size();
        scalar(len, 8);
        body(*this);
        len = out_.size() - len_at - 8;
        for (size_t k = 0; k < 8; ++k) out_[len_at + k] = uint8_t(len >> (8 * k));
    }

private:
    std::vector<uint8_t>& out_;
};

// Hashes the fields (FNV-1a 64 of what Writer would write): the idle checks.
class Hasher : public Archive<Hasher> {
public:
    static constexpr bool loading = false;
    void scalar(uint64_t& x, size_t n) { for (size_t i = 0; i < n; ++i) mix(uint8_t(x >> (8 * i))); }
    void bytes(const void* p, size_t n) { for (size_t i = 0; i < n; ++i) mix(static_cast<const uint8_t*>(p)[i]); }
    void count(uint32_t& n) { uint64_t x = n; scalar(x, 4); }
    bool ok() const { return true; }
    bool stores() const { return false; }
    template<class S> void check(bool, const S&) {}
    uint64_t hash() const { return h_; }

private:
    void mix(uint8_t b) { h_ = (h_ ^ b) * 0x100000001B3ull; }
    uint64_t h_ = 0xCBF29CE484222325ull;
};

// Reads the fields from [p, p + n).  Every read is bounds-checked: past
// the end the reader fails (error() says where) and stores nothing more.
// Dry: reads and checks everything, stores nothing (a file is checked whole
// before a load changes the machine).
class Reader : public Archive<Reader> {
public:
    static constexpr bool loading = true;
    Reader(const uint8_t* p, size_t n, std::string what, bool dry = false)
        : p_(p), n_(n), what_(std::move(what)), dry_(dry) {}

    bool ok() const { return err_.empty(); }
    bool dry() const { return dry_; }
    bool set_dry(bool d) { const bool was = dry_; dry_ = d; return was; }
    // Whether this pass changes the machine: a state function's own
    // assignments (beyond its fields) go under `if (ar.stores())`.
    bool stores() const { return ok() && !dry_; }
    // A condition on what was read; false fails the reader with `why`.
    void check(bool cond, const std::string& why) { if (!cond) fail(why); }
    const std::string& error() const { return err_; }
    void fail(const std::string& why) { if (err_.empty()) err_ = what_ + ": " + why; }
    size_t pos() const { return pos_; }
    size_t left() const { return ok() ? n_ - pos_ : 0; }
    bool at_end() const { return ok() && pos_ == n_; }

    template<class T, class V> void store(T& dst, V&& v) { if (ok() && !dry_) dst = std::forward<V>(v); }
    void scalar(uint64_t& x, size_t n) {
        x = 0;
        if (!take(n)) return;
        for (size_t i = 0; i < n; ++i) x |= uint64_t(p_[pos_ - n + i]) << (8 * i);
    }
    void bytes(void* dst, size_t n) {
        if (take(n) && !dry_ && n) std::memcpy(dst, p_ + pos_ - n, n);
    }
    void count(uint32_t& n) {
        uint64_t x = 0;
        scalar(x, 4);
        if (ok() && x > left()) fail("a count of " + std::to_string(x) + " runs past the end");
        n = ok() ? uint32_t(x) : 0;
    }
    // n raw bytes in place (nullptr past the end).
    const uint8_t* skip(size_t n) { return take(n) ? p_ + pos_ - n : nullptr; }

private:
    bool take(size_t n) {
        if (!ok()) return false;
        if (n > n_ - pos_) {
            fail("truncated (" + std::to_string(n) + " bytes wanted at offset " + std::to_string(pos_) + ", " +
                 std::to_string(n_ - pos_) + " left)");
            return false;
        }
        pos_ += n;
        return true;
    }
    const uint8_t* p_;
    size_t n_;
    size_t pos_ = 0;
    std::string what_;
    std::string err_;
    bool dry_;
};

// A section as framed in the body.
struct SectionView {
    uint32_t id = 0;
    uint32_t version = 0;
    const uint8_t* data = nullptr;
    size_t size = 0;
};

// Splits a body into its sections; false (and r's error) if one is cut short.
inline bool split_sections(Reader& r, std::vector<SectionView>& out) {
    while (r.ok() && !r.at_end()) {
        uint64_t id = 0, version = 0, len = 0;
        r.scalar(id, 4);
        r.scalar(version, 4);
        r.scalar(len, 8);
        if (!r.ok()) break;
        if (len > r.left()) {
            r.fail("section " + fourcc_name(uint32_t(id)) + " is " + std::to_string(len) +
                   " bytes, past the end of the body");
            break;
        }
        out.push_back({uint32_t(id), uint32_t(version), r.skip(size_t(len)), size_t(len)});
    }
    return r.ok();
}

}  // namespace save_state
