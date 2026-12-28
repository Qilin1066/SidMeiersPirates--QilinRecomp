#pragma once

#include <cstddef>
#include <functional>
#include <list>
#include <stdexcept>
#include <unordered_map>

namespace pirates::smoke {

template <typename... Fields>
std::size_t hash_vulkan_state(Fields... fields) noexcept {
    std::size_t hash{};
    ((hash ^= std::hash<Fields>{}(fields) + 0x9e3779b9u + (hash << 6) + (hash >> 2)), ...);
    return hash;
}

// Each logical device uses its own cache. Values can retain resources after an entry is evicted.
template <typename Key, typename Value, typename Hash>
class VulkanResourceCache {
public:
    explicit VulkanResourceCache(std::size_t capacity) : capacity_(capacity) {
        if (!capacity) {
            throw std::invalid_argument("Vulkan resource cache capacity must be positive");
        }
    }
    VulkanResourceCache(const VulkanResourceCache&) = delete;
    VulkanResourceCache& operator=(const VulkanResourceCache&) = delete;

    template <typename Create>
    Value acquire(const Key& key, const Create& create) {
        if (const auto found = entries_.find(key); found != entries_.end()) {
            order_.splice(order_.begin(), order_, found->second.position);
            return found->second.value;
        }
        const auto value = create();
        const auto position = order_.insert(order_.begin(), key);
        try {
            entries_.emplace(key, Entry{value, position});
        } catch (...) {
            order_.erase(position);
            throw;
        }
        if (entries_.size() > capacity_) {
            entries_.erase(order_.back());
            order_.pop_back();
        }
        return value;
    }

private:
    struct Entry {
        Value value;
        typename std::list<Key>::iterator position;
    };

    std::size_t capacity_;
    std::list<Key> order_;
    std::unordered_map<Key, Entry, Hash> entries_;
};

} // namespace pirates::smoke
