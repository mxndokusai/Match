#pragma once

#include <bit>
#include <constants.hpp>
#include <cstdlib>
#include <memory>
#include <new>
#include <vector>

template <typename Key, typename Value, typename Hash = std::hash<Key>>
class FlatHashMap {
private:
  struct alignas(64) Slot {
    size_t hash;
    alignas(alignof(Key)) std::byte key_storage[sizeof(Key)];
    alignas(alignof(Value)) std::byte value_storage[sizeof(Value)];
    Slot() : hash(0) {}

    Key *key_ptr() {
      return std::launder(reinterpret_cast<Key *>(key_storage));
    }
    Value *value_ptr() {
      return std::launder(reinterpret_cast<Value *>(value_storage));
    }
    const Key *key_ptr() const {
      return std::launder(reinterpret_cast<const Key *>(key_storage));
    }
    const Value *value_ptr() const {
      return std::launder(reinterpret_cast<const Value *>(value_storage));
    }
  };

  static_assert(sizeof(Key) + sizeof(Value) + sizeof(size_t) <= 64,
                "Slot contents must fit in 64 bytes");

  std::vector<Slot> table_;
  size_t size_;
  size_t capacity_;
  size_t tombstone_count_;
  Hash hash_fn_;

  static bool is_empty(const Slot &s) { return s.hash == EMPTY_HASH; }
  static bool is_tombstone(const Slot &s) { return s.hash == TOMBSTONE_HASH; }
  static size_t make_hash(size_t h) {
    return (h == EMPTY_HASH || h == TOMBSTONE_HASH) ? 2 : h;
  }
  size_t probe(size_t index, size_t i) const {
    return (index + i) & (capacity_ - 1);
  }

  void destroy_slot(Slot &slot) {
    if (!is_empty(slot) && !is_tombstone(slot)) {
      std::destroy_at(slot.key_ptr());
      std::destroy_at(slot.value_ptr());
    }
  }

  void rehash(size_t new_capacity) {
    std::vector<Slot> old = std::move(table_);
    table_.clear();
    table_.resize(new_capacity);
    capacity_ = new_capacity;
    tombstone_count_ = 0;
    for (auto &slot : old) {
      if (!is_empty(slot) && !is_tombstone(slot))
        insert_internal(slot.hash, std::move(*slot.key_ptr()),
                        std::move(*slot.value_ptr()));
      destroy_slot(slot);
    }
  }

  template <typename K, typename V>
  void insert_internal(size_t hash, K &&key, V &&value) {
    size_t index = hash & (capacity_ - 1);
    for (size_t i = 0; i < capacity_; ++i) {
      size_t pos = probe(index, i);
      if (is_empty(table_[pos]) || is_tombstone(table_[pos])) {
        if (is_tombstone(table_[pos]))
          --tombstone_count_;
        table_[pos].hash = hash;
        std::construct_at(table_[pos].key_ptr(), std::forward<K>(key));
        std::construct_at(table_[pos].value_ptr(), std::forward<V>(value));
        return;
      }
    }
    // Compiling with -fno-exceptions so just silently fail.
    // throw std::runtime_error("Hash table is full");
  }

  size_t find_slot(const Key &key, size_t hash) const {
    size_t index = hash & (capacity_ - 1);
    for (size_t i = 0; i < capacity_; ++i) {
      size_t pos = probe(index, i);
      if (is_empty(table_[pos]))
        return capacity_;
      if (is_tombstone(table_[pos]))
        continue;
      if (table_[pos].hash == hash && *table_[pos].key_ptr() == key)
        return pos;
    }
    return capacity_;
  }

public:
  using key_type = Key;
  using mapped_type = Value;

  FlatHashMap()
      : size_(0), capacity_(INITIAL_CAPACITY), tombstone_count_(0), hash_fn_() {
    table_.resize(capacity_);
  }
  explicit FlatHashMap(size_t expected_size)
      : size_(0), capacity_(std::bit_ceil(
                      static_cast<size_t>(expected_size / MAX_LOAD_FACTOR))),
        tombstone_count_(0), hash_fn_() {
    table_.resize(capacity_);
  }
  ~FlatHashMap() {
    for (auto &s : table_)
      destroy_slot(s);
  }

  FlatHashMap(const FlatHashMap &) = delete;
  FlatHashMap &operator=(const FlatHashMap &) = delete;
  FlatHashMap(FlatHashMap &&o) noexcept
      : table_(std::move(o.table_)), size_(o.size_), capacity_(o.capacity_),
        tombstone_count_(o.tombstone_count_), hash_fn_(std::move(o.hash_fn_)) {
    o.size_ = o.capacity_ = o.tombstone_count_ = 0;
  }
  FlatHashMap &operator=(FlatHashMap &&o) noexcept {
    if (this != &o) {
      for (auto &s : table_)
        destroy_slot(s);
      table_ = std::move(o.table_);
      size_ = o.size_;
      capacity_ = o.capacity_;
      tombstone_count_ = o.tombstone_count_;
      hash_fn_ = std::move(o.hash_fn_);
      o.size_ = o.capacity_ = o.tombstone_count_ = 0;
    }
    return *this;
  }

  size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }
  size_t capacity() const noexcept { return capacity_; }

  void clear() {
    for (auto &s : table_) {
      destroy_slot(s);
      s.hash = EMPTY_HASH;
    }
    size_ = tombstone_count_ = 0;
  }

  template <typename K, typename V>
  std::pair<Value *, bool> insert(K &&key, V &&value) {
    double load = static_cast<double>(size_ + 1) / capacity_;
    double ratio = static_cast<double>(tombstone_count_) / capacity_;
    if (load > MAX_LOAD_FACTOR || ratio > MAX_TOMBSTONE_RATIO)
      rehash(capacity_ * 2);

    size_t hash = make_hash(hash_fn_(key));
    size_t index = hash & (capacity_ - 1);
    size_t first_tombstone = capacity_;

    for (size_t i = 0; i < capacity_; ++i) {
      size_t pos = probe(index, i);
      if (is_empty(table_[pos])) {
        size_t ins = (first_tombstone != capacity_) ? first_tombstone : pos;
        if (first_tombstone != capacity_)
          --tombstone_count_;
        table_[ins].hash = hash;
        std::construct_at(table_[ins].key_ptr(), std::forward<K>(key));
        std::construct_at(table_[ins].value_ptr(), std::forward<V>(value));
        ++size_;
        return {table_[ins].value_ptr(), true};
      }
      if (is_tombstone(table_[pos]) && first_tombstone == capacity_) {
        first_tombstone = pos;
        continue;
      }
      if (!is_tombstone(table_[pos]) && table_[pos].hash == hash &&
          *table_[pos].key_ptr() == key) {
        *table_[pos].value_ptr() = std::forward<V>(value);
        return {table_[pos].value_ptr(), false};
      }
    }
    // Compiling with -fno-exceptions so just silently fail.
    // throw std::runtime_error("Hash table is full");
    return {nullptr, false};
  }

  Value *find(const Key &key) {
    size_t p = find_slot(key, make_hash(hash_fn_(key)));
    return p == capacity_ ? nullptr : table_[p].value_ptr();
  }
  const Value *find(const Key &key) const {
    size_t p = find_slot(key, make_hash(hash_fn_(key)));
    return p == capacity_ ? nullptr : table_[p].value_ptr();
  }

  Value &operator[](const Key &key) {
    size_t p = find_slot(key, make_hash(hash_fn_(key)));
    if (p != capacity_)
      return *table_[p].value_ptr();
    Value *v = insert(key, Value{}).first;
    if (!v) [[unlikely]]
      std::terminate();
    return *v;
  }

  bool contains(const Key &key) const { return find(key) != nullptr; }

  bool erase(const Key &key) {
    size_t hash = make_hash(hash_fn_(key));
    size_t pos = find_slot(key, hash);
    if (pos == capacity_)
      return false;
    destroy_slot(table_[pos]);
    table_[pos].hash = TOMBSTONE_HASH;
    ++tombstone_count_;
    --size_;
    if (static_cast<double>(tombstone_count_) / capacity_ >
            MAX_TOMBSTONE_RATIO &&
        size_ > 0)
      rehash(capacity_);
    return true;
  }
};
