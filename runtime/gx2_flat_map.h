#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace gx2 {

template<class Key, class Value, class Hash = std::hash<Key>, class Eq = std::equal_to<Key>>
class FlatMap {
    using Entry = std::pair<const Key, Value>;
    static constexpr uint8_t empty_slot = 0, deleted = 0x7f, occupied = 0x80;
    std::vector<uint8_t> control;
    std::vector<std::optional<Entry>> entries;
    size_t count{}, used{};
    [[no_unique_address]] Hash hash{};
    [[no_unique_address]] Eq equal{};

    // Guest addresses and handles often have identical low bits.
    size_t mixed_hash(const Key &key) const {
        uint64_t h = hash(key);
        h = (h ^ (h >> 32)) * 0x9e3779b97f4a7c15ull;
        return size_t(h ^ (h >> 29));
    }

    // Always leave an empty slot to terminate the probe, even after many erases.
    size_t locate(const Key &key, size_t h) const {
        const size_t mask = control.size() - 1;
        const uint8_t tag = occupied | (h & 0x7f);
        size_t free = control.size();
        for (size_t i = (h >> 7) & mask;; i = (i + 1) & mask) {
            if (control[i] == empty_slot) return free == control.size() ? i : free;
            if (control[i] == tag && equal(entries[i]->first, key)) return i;
            if (control[i] == deleted && free == control.size()) free = i;
        }
    }

    void rehash(size_t capacity) {
        std::vector<uint8_t> next_control(capacity);
        std::vector<std::optional<Entry>> next(capacity);
        for (auto &[key, value] : *this) {
            const size_t h = mixed_hash(key);
            size_t i = (h >> 7) & (capacity - 1);
            while (next_control[i]) i = (i + 1) & (capacity - 1);
            next[i].emplace(key, std::move_if_noexcept(value));
            next_control[i] = occupied | (h & 0x7f);
        }
        control.swap(next_control);
        entries.swap(next);
        used = count;
    }

    template<bool Const>
    class Iterator {
        friend class FlatMap;
        template<bool>
        friend class Iterator;
        using Map = std::conditional_t<Const, const FlatMap, FlatMap>;
        Map *map{};
        size_t index{};
        Iterator(Map *map, size_t index) : map(map), index(index) {}
        void skip() {
            while (index < map->control.size() && map->control[index] < occupied) ++index;
        }

    public:
        using value_type = Entry;
        using difference_type = ptrdiff_t;
        using iterator_category = std::forward_iterator_tag;
        using reference = std::conditional_t<Const, const Entry &, Entry &>;
        using pointer = std::conditional_t<Const, const Entry *, Entry *>;
        Iterator() = default;
        template<bool C = Const>
            requires C
        Iterator(const Iterator<false> &it) : map(it.map), index(it.index) {}
        reference operator*() const { return *map->entries[index]; }
        pointer operator->() const { return &**this; }
        Iterator &operator++() {
            ++index;
            skip();
            return *this;
        }
        Iterator operator++(int) {
            auto prev = *this;
            ++*this;
            return prev;
        }
        bool operator==(const Iterator &) const = default;
    };

public:
    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;
    size_t size() const { return count; }
    bool empty() const { return !count; }
    iterator begin() {
        iterator it(this, 0);
        it.skip();
        return it;
    }
    const_iterator begin() const {
        const_iterator it(this, 0);
        it.skip();
        return it;
    }
    iterator end() { return {this, control.size()}; }
    const_iterator end() const { return {this, control.size()}; }

    void reserve(size_t n) {
        if (n <= control.size() * 3 / 4) return;
        size_t capacity = 8;
        while (n > capacity * 3 / 4) {
            if (capacity > entries.max_size() / 2) throw std::length_error("flat map capacity");
            capacity *= 2;
        }
        rehash(capacity);
    }
    const_iterator find(const Key &key) const {
        if (!count) return end();
        const size_t i = locate(key, mixed_hash(key));
        return control[i] >= occupied ? const_iterator(this, i) : end();
    }
    iterator find(const Key &key) { return {this, std::as_const(*this).find(key).index}; }
    bool contains(const Key &key) const { return find(key) != end(); }
    template<class... Args>
    std::pair<iterator, bool> try_emplace(const Key &key, Args &&...args) {
        if (control.empty()) rehash(8);
        const size_t h = mixed_hash(key);
        size_t i = locate(key, h);
        if (control[i] >= occupied) return {{this, i}, false};
        if (control[i] == empty_slot && used >= control.size() * 3 / 4) {
            rehash(count < control.size() / 2 ? control.size() : control.size() * 2);
            i = locate(key, h);
        }
        entries[i].emplace(std::piecewise_construct, std::tie(key), std::forward_as_tuple(std::forward<Args>(args)...));
        if (control[i] == empty_slot) ++used;
        control[i] = occupied | (h & 0x7f);
        ++count;
        return {{this, i}, true};
    }
    Value &operator[](const Key &key) { return try_emplace(key).first->second; }
    iterator erase(const_iterator it) {
        entries[it.index].reset();
        control[it.index] = deleted;
        --count;
        return ++iterator(this, it.index);
    }
    size_t erase(const Key &key) {
        auto it = find(key);
        if (it == end()) return 0;
        erase(it);
        return 1;
    }
    template<class Predicate>
    size_t erase_if(Predicate pred) {
        const auto before = count;
        for (auto it = begin(); it != end();)
            if (pred(*it)) it = erase(it);
            else ++it;
        return before - count;
    }
    void clear() {
        if (!used) return;
        for (auto it = begin(); it != end(); ++it) entries[it.index].reset();
        std::fill(control.begin(), control.end(), empty_slot);
        count = used = 0;
    }
};

template<class Key, class Hash = std::hash<Key>, class Eq = std::equal_to<Key>>
class FlatSet {
    struct Empty {};
    using Map = FlatMap<Key, Empty, Hash, Eq>;
    Map map;

public:
    struct iterator {
        typename Map::const_iterator it;
        using value_type = Key;
        using difference_type = ptrdiff_t;
        using iterator_category = std::forward_iterator_tag;
        const Key &operator*() const { return it->first; }
        const Key *operator->() const { return &it->first; }
        iterator &operator++() {
            ++it;
            return *this;
        }
        iterator operator++(int) {
            auto prev = *this;
            ++*this;
            return prev;
        }
        bool operator==(const iterator &) const = default;
    };
    void reserve(size_t n) { map.reserve(n); }
    bool empty() const { return map.empty(); }
    size_t size() const { return map.size(); }
    iterator begin() const { return {map.begin()}; }
    iterator end() const { return {map.end()}; }
    iterator find(const Key &key) const { return {map.find(key)}; }
    bool contains(const Key &key) const { return map.contains(key); }
    std::pair<iterator, bool> insert(const Key &key) {
        const auto [it, added] = map.try_emplace(key);
        return {{it}, added};
    }
    iterator erase(iterator it) { return {map.erase(it.it)}; }
    size_t erase(const Key &key) { return map.erase(key); }
    void clear() { map.clear(); }
};

template<class T>
class SlabPool {
    static constexpr size_t chunk_size = 64;
    struct Slot {
        alignas(T) std::byte bytes[sizeof(T)];
        Slot *next;
        T *value() { return std::launder(reinterpret_cast<T *>(bytes)); }
        ~Slot() {
            if (next == this) std::destroy_at(value());
        }
    };
    std::vector<std::unique_ptr<Slot[]>> chunks;
    Slot *free{};

public:
    SlabPool() = default;
    SlabPool(const SlabPool &) = delete;
    SlabPool &operator=(const SlabPool &) = delete;
    template<class... Args>
    T *create(Args &&...args) {
        if (!free) {
            auto &chunk = chunks.emplace_back(std::make_unique<Slot[]>(chunk_size));
            for (size_t i = 0; i < chunk_size; ++i) {
                chunk[i].next = free;
                free = &chunk[i];
            }
        }
        auto *slot = free;
        auto *value = std::construct_at(reinterpret_cast<T *>(slot->bytes), std::forward<Args>(args)...);
        free = slot->next;
        slot->next = slot;
        return value;
    }
    void destroy(T *value) {
        auto *slot = std::launder(reinterpret_cast<Slot *>(value));
        std::destroy_at(value);
        slot->next = free;
        free = slot;
    }
};

// Only the pointers move during a rehash. Erase and clear return their objects to the pool.
template<class Key, class T, class Hash = std::hash<Key>>
class SlabMap {
    SlabPool<T> pool;
    FlatMap<Key, T *, Hash> map;

public:
    auto begin() { return map.begin(); }
    auto end() { return map.end(); }
    auto begin() const { return map.begin(); }
    auto end() const { return map.end(); }
    size_t size() const { return map.size(); }
    bool empty() const { return map.empty(); }
    T *get(const Key &key) {
        auto it = map.find(key);
        return it == map.end() ? nullptr : it->second;
    }
    const T *get(const Key &key) const {
        auto it = map.find(key);
        return it == map.end() ? nullptr : it->second;
    }
    T &at(const Key &key) {
        if (auto *value = get(key)) return *value;
        throw std::out_of_range("missing slab entry");
    }
    const T &at(const Key &key) const {
        if (auto *value = get(key)) return *value;
        throw std::out_of_range("missing slab entry");
    }
    template<class... Args>
    std::pair<T *, bool> try_emplace(const Key &key, Args &&...args) {
        auto [it, added] = map.try_emplace(key);
        if (added) {
            try {
                it->second = pool.create(std::forward<Args>(args)...);
            } catch (...) {
                map.erase(it);
                throw;
            }
        }
        return {it->second, added};
    }
    T &operator[](const Key &key) { return *try_emplace(key).first; }
    auto erase(typename FlatMap<Key, T *, Hash>::iterator it) {
        pool.destroy(it->second);
        return map.erase(it);
    }
    void erase(const Key &key) {
        if (auto it = map.find(key); it != map.end()) erase(it);
    }
    template<class Predicate>
    size_t erase_if(Predicate pred) {
        const auto before = size();
        for (auto it = begin(); it != end();)
            if (pred(it->first, *it->second)) it = erase(it);
            else ++it;
        return before - size();
    }
    void clear() {
        if (map.empty()) return;
        for (auto &[key, value] : map) pool.destroy(value);
        map.clear();
    }
};

}
