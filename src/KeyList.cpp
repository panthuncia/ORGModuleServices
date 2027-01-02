#include <ORGModuleServices/KeyList.h>

#include <ORGModuleServices/PathText.h>

#include <charconv>
#include <fstream>
#include <utility>

namespace org::services {

namespace {

bool ReadLine(std::ifstream& a_in, std::string& a_line) {
    if (!std::getline(a_in, a_line)) {
        return false;
    }
    if (!a_line.empty() && a_line.back() == '\r') {
        a_line.pop_back();
    }
    return true;
}

/** @brief Empty when malformed. */
KeyWords ParseWords(std::string_view a_text) {
    KeyWords words;
    const char* at = a_text.data();
    const char* const end = at + a_text.size();
    for (;;) {
        while (at != end && *at == ' ') {
            ++at;
        }
        if (at == end) {
            return words;
        }
        std::uint32_t word = 0;
        const auto result = std::from_chars(at, end, word);
        if (result.ec != std::errc{} || (result.ptr != end && *result.ptr != ' ')) {
            return {};
        }
        words.push_back(word);
        at = result.ptr;
    }
}

}  // namespace

KeyFile ReadKeyFile(const std::filesystem::path& a_path, std::string_view a_version, std::size_t a_limitPerTag) {
    KeyFile file;
    std::ifstream in{ a_path, std::ios::binary };
    if (!in) {
        return file;
    }
    std::string line;
    if (!a_version.empty() && (!ReadLine(in, line) || line != a_version)) {
        file.otherVersion = true;
        return file;
    }
    while (ReadLine(in, line)) {
        if (line.empty()) {
            continue;
        }
        const auto tab = line.find('\t');
        auto words = tab == std::string::npos || tab == 0 ? KeyWords{} : ParseWords(std::string_view(line).substr(tab + 1));
        if (words.empty()) {
            ++file.skipped;
            continue;
        }
        auto& keys = file.keys[line.substr(0, tab)];
        if (keys.size() >= a_limitPerTag) {
            ++file.skipped;
            continue;
        }
        keys.insert(std::move(words));
        ++file.read;
    }
    return file;
}

KeyList::KeyList(Desc a_desc) : m_desc(std::move(a_desc)) {
    auto file = ReadKeyFile(m_desc.path, m_desc.version, m_desc.limitPerTag);
    if (file.otherVersion) {
        m_desc.log("written for another version, so it starts empty", false);
        SaveSoon();
        return;
    }
    m_keys = std::move(file.keys);
    m_desc.log(std::to_string(file.read) + " keys listed" + (file.skipped ? " (" + std::to_string(file.skipped) + " lines skipped)" : std::string()), false);
}

void KeyList::Record(const std::string& a_tag, const KeyWords& a_words) {
    {
        std::scoped_lock lock(m_lock);
        auto& keys = m_keys[a_tag];
        if (keys.size() >= m_desc.limitPerTag) {
            if (!keys.contains(a_words) && m_full.insert(a_tag).second) {
                m_desc.log(a_tag + " has " + std::to_string(keys.size()) + " keys, its most, so no more are listed", true);
            }
            return;
        }
        if (!keys.insert(a_words).second) {
            return;
        }
    }
    SaveSoon();
}

void KeyList::Forget(const std::string& a_tag, const KeyWords& a_words) {
    {
        std::scoped_lock lock(m_lock);
        const auto keys = m_keys.find(a_tag);
        if (keys == m_keys.end() || !keys->second.erase(a_words)) {
            return;
        }
    }
    SaveSoon();
}

KeyLines KeyList::Keys() const {
    std::scoped_lock lock(m_lock);
    return m_keys;
}

void KeyList::SaveSoon() {
    // A change during a save queues the next one.
    if (m_saveQueued.exchange(true)) {
        return;
    }
    if (!m_desc.saveSoon([this] {
            m_saveQueued.store(false);
            Save();
        })) {
        m_desc.log("the save was refused", true);
        m_saveQueued.store(false);
    }
}

void KeyList::Save() {
    std::scoped_lock saving(m_saveLock);
    std::string text;
    if (!m_desc.version.empty()) {
        text = m_desc.version + '\n';
    }
    {
        std::scoped_lock lock(m_lock);
        for (const auto& [tag, keys] : m_keys) {
            for (const auto& words : keys) {
                text += tag;
                char separator = '\t';
                for (const auto word : words) {
                    text += std::exchange(separator, ' ');
                    text += std::to_string(word);
                }
                text += '\n';
            }
        }
    }
    std::error_code error;
    std::filesystem::create_directories(m_desc.path.parent_path(), error);
    auto temporary = m_desc.path;
    temporary += ".tmp";
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    // A full disk cuts the text short. The file from before is worth more.
    if (!out) {
        m_desc.log(PathText(temporary) + " could not be written", true);
        return;
    }
    m_desc.rename(temporary, m_desc.path, error);
    if (error) {
        m_desc.log(PathText(m_desc.path) + " could not be replaced: " + error.message(), true);
    }
}

}  // namespace org::services
