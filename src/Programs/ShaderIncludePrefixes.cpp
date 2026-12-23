#include <ORGModuleServices/Programs/ShaderIncludePrefixes.h>

#include <algorithm>
#include <mutex>
#include <utility>

namespace org::services {

namespace {

std::mutex& TableMutex() {
    static std::mutex mutex;
    return mutex;
}

std::vector<ShaderIncludePrefix>& Table() {
    static std::vector<ShaderIncludePrefix> table;
    return table;
}

std::string NormalizePrefix(std::string prefix) {
    std::replace(prefix.begin(), prefix.end(), '\\', '/');
    if (!prefix.empty() && prefix.back() != '/')
        prefix.push_back('/');
    return prefix;
}

// The path as UTF-8 with forward slashes, so it compares against a prefix whatever the platform's separator.
std::string GenericUtf8(const std::filesystem::path& path) {
    const std::u8string text = path.lexically_normal().generic_u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

std::filesystem::path FromUtf8(std::string_view text) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

} // namespace

void RegisterShaderIncludePrefix(std::string prefix, std::filesystem::path directory) {
    prefix = NormalizePrefix(std::move(prefix));
    if (prefix.empty())
        return;
    std::scoped_lock lock(TableMutex());
    auto& table = Table();
    const auto found = std::find_if(table.begin(), table.end(), [&](const ShaderIncludePrefix& entry) { return entry.prefix == prefix; });
    if (found != table.end())
        found->directory = std::move(directory);
    else
        table.push_back({ std::move(prefix), std::move(directory) });
}

void UnregisterShaderIncludePrefix(std::string_view prefix) {
    const std::string normalized = NormalizePrefix(std::string(prefix));
    std::scoped_lock lock(TableMutex());
    auto& table = Table();
    std::erase_if(table, [&](const ShaderIncludePrefix& entry) { return entry.prefix == normalized; });
}

std::vector<ShaderIncludePrefix> ShaderIncludePrefixes() {
    std::scoped_lock lock(TableMutex());
    return Table();
}

std::optional<std::filesystem::path> ResolveShaderIncludePrefix(const std::filesystem::path& relativeName,
    std::span<const ShaderIncludePrefix> prefixes) {
    if (prefixes.empty() || relativeName.empty() || relativeName.has_root_path())
        return std::nullopt;
    const std::string name = GenericUtf8(relativeName);
    for (const auto& entry : prefixes) {
        const std::string_view prefix = entry.prefix;
        if (prefix.empty() || name.size() <= prefix.size() || std::string_view(name).substr(0, prefix.size()) != prefix)
            continue;
        return (entry.directory / FromUtf8(std::string_view(name).substr(prefix.size()))).lexically_normal();
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> RedirectShaderInclude(const std::filesystem::path& requested,
    std::span<const std::filesystem::path> bases, std::span<const ShaderIncludePrefix> prefixes) {
    if (prefixes.empty())
        return std::nullopt;
    const std::filesystem::path normal = requested.lexically_normal();
    for (const auto& base : bases) {
        if (base.empty())
            continue;
        const std::filesystem::path relative = normal.lexically_relative(base.lexically_normal());
        if (relative.empty() || *relative.begin() == ".." || relative == ".")
            continue;
        if (auto resolved = ResolveShaderIncludePrefix(relative, prefixes))
            return resolved;
    }
    return std::nullopt;
}

namespace {
constexpr std::string_view kPrefixFact = "include prefix ";
}

std::vector<std::string> ShaderIncludePrefixFacts(const std::filesystem::path& requested, std::span<const std::filesystem::path> bases) {
    std::vector<std::string> names;
    const std::filesystem::path normal = requested.lexically_normal();
    for (const auto& base : bases) {
        if (base.empty())
            continue;
        const std::filesystem::path relative = normal.lexically_relative(base.lexically_normal());
        // A name with no folder starts with no prefix.
        if (relative.empty() || *relative.begin() == ".." || !relative.has_parent_path())
            continue;
        std::string name = std::string(kPrefixFact) + GenericUtf8(*relative.begin()) + "/";
        if (std::find(names.begin(), names.end(), name) == names.end())
            names.push_back(std::move(name));
    }
    return names;
}

std::string ShaderIncludePrefixFact(std::string_view name, std::span<const ShaderIncludePrefix> prefixes, const std::filesystem::path& root) {
    std::string value;
    if (!name.starts_with(kPrefixFact))
        return value;
    const std::string_view folder = name.substr(kPrefixFact.size());
    std::vector<std::string> lines;
    for (const auto& entry : prefixes) {
        if (!std::string_view(entry.prefix).starts_with(folder))
            continue;
        // "WindShaders/" and "WindShaders" are one folder.
        std::filesystem::path directory = entry.directory.lexically_normal();
        if (!directory.has_filename() && directory.has_parent_path())
            directory = directory.parent_path();
        const std::filesystem::path relative = root.empty() ? std::filesystem::path{} : directory.lexically_relative(root);
        const bool inside = !relative.empty() && *relative.begin() != "..";
        std::string text = GenericUtf8(inside ? relative : directory);
#if defined(_WIN32)
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c); });
#endif
        lines.push_back(entry.prefix + "\x1f" + text + "\n");
    }
    // In prefix order: processes may register them in different orders.
    std::sort(lines.begin(), lines.end());
    for (const auto& line : lines)
        value += line;
    return value;
}

} // namespace org::services
