#pragma once

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace org::async {

/**
 * @brief The distinct keys some users name, each counted. One owner thread.
 * Take tells which keys came and went since the last Take, so a key that went and came back in between is no change.
 */
template <class Key, class Hash = std::hash<Key>>
class CountedSet {
public:
    void Add(const Key& a_key) {
        auto& entry = entries[a_key];
        if (entry.count++ == 0) Note(a_key, entry);
    }

    /** @brief Undoes one Add of the key. */
    void Release(const Key& a_key) {
        const auto it = entries.find(a_key);
        if (it != entries.end() && it->second.count && --it->second.count == 0) Note(a_key, it->second);
    }

    /** @brief Releases every key wholly. The next Take tells the difference to what is added again. */
    void ReleaseAll() {
        for (auto& [key, entry] : entries)
            if (entry.count) {
                entry.count = 0;
                Note(key, entry);
            }
    }

    /** @brief Forgets the keys and what Take told of them. */
    void Reset() {
        entries.clear();
        moved.clear();
    }

    /** @brief Calls a_changed(key, whether it is in the set now) for each key that came or went. False if none did. */
    template <class Changed>
    bool Take(Changed&& a_changed) {
        bool any = false;
        for (const auto& key : moved) {
            const auto it = entries.find(key);
            auto& entry = it->second;
            entry.noted = false;
            const bool present = entry.count != 0;
            if (present != entry.told) {
                entry.told = present;
                any = true;
                a_changed(key, present);
            }
            if (!present) entries.erase(it);
        }
        moved.clear();
        return any;
    }

    /** @brief In no particular order, which stands while no key comes or goes. */
    template <class Each>
    void ForEach(Each&& a_each) const {
        for (const auto& [key, entry] : entries)
            if (entry.count) a_each(key);
    }

private:
    struct Entry {
        std::uint32_t count = 0;
        bool told = false;   // in the set at the last Take
        bool noted = false;  // on `moved`
    };

    void Note(const Key& a_key, Entry& a_entry) {
        if (a_entry.noted) return;
        a_entry.noted = true;
        moved.push_back(a_key);
    }

    std::unordered_map<Key, Entry, Hash> entries;
    std::vector<Key> moved;
};
}
