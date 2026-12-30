#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace org::services {

/** @brief A key as words. The host decides what they mean. */
using KeyWords = std::vector<std::uint32_t>;
/** @brief Keys by tag, such as the kind of pipeline they name. */
using KeyLines = std::map<std::string, std::set<KeyWords>>;

struct KeyFile {
    KeyLines keys;
    std::size_t read = 0;
    std::size_t skipped = 0;    // malformed lines, and those past a tag's limit
    bool otherVersion = false;  // written for another version, so nothing was read
};

/**
 * @brief Reads a key list's file. A line is `<tag>\t<words>`, the words in decimal. With a_version, the first line must be it.
 * A missing file has no keys.
 */
KeyFile ReadKeyFile(const std::filesystem::path& a_path, std::string_view a_version, std::size_t a_limitPerTag);

/**
 * @brief The keys earlier sessions used, kept in a text file, so a host can build at its start what it will need (pipelines, say).
 *
 * The constructor reads the file. A change saves it soon after, whole, through a temporary file. Any thread.
 */
class KeyList {
public:
    struct Desc {
        std::filesystem::path path;
        /** @brief The file's first line. A file with another one is ignored and written anew. Empty: the file has no such line. */
        std::string version;
        /** @brief So a broken file cannot make a start build without bound. */
        std::size_t limitPerTag = 4096;
        /** @brief Replaces the second path by the first. */
        std::function<void(const std::filesystem::path&, const std::filesystem::path&, std::error_code&)> rename;
        /** @brief Runs a save a little later, on a thread that may block. Changes until then are in it. False when it refused. */
        std::function<bool(std::function<void()>)> saveSoon;
        std::function<void(const std::string& a_text, bool a_warning)> log;
    };

    explicit KeyList(Desc a_desc);
    KeyList(const KeyList&) = delete;
    KeyList& operator=(const KeyList&) = delete;

    /** @brief Does nothing for a listed key, or when the tag is at its limit. */
    void Record(const std::string& a_tag, const KeyWords& a_words);
    void Forget(const std::string& a_tag, const KeyWords& a_words);
    KeyLines Keys() const;

private:
    void SaveSoon();
    void Save();

    const Desc m_desc;
    mutable std::mutex m_lock;
    KeyLines m_keys;
    std::set<std::string> m_full;  // tags whose limit was logged
    std::mutex m_saveLock;
    std::atomic<bool> m_saveQueued{ false };
};

}  // namespace org::services
