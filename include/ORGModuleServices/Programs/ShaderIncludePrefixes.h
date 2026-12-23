#pragma once

// Virtual include prefixes: per-module shader roots. A module registers a prefix such as "Hair/" for its shader folder, and a
// host registers one such as "host/" for the HLSL it supplies to modules. A program source or an #include whose path,
// relative to the shader root or an include directory, starts with a registered prefix is read from that prefix's folder
// instead. With nothing registered every path resolves exactly as before.

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace org::services {

struct ShaderIncludePrefix {
    // Forward slashes, ending in '/', e.g. "Hair/". Matched case-sensitively against the start of a relative path.
    std::string prefix;
    std::filesystem::path directory;
};

// Any thread. Adds prefix, or points an existing one at directory. The prefix gets a trailing '/' and forward slashes. Register a
// module's prefix before the programs that use it build: a build reads the table when it starts.
void RegisterShaderIncludePrefix(std::string prefix, std::filesystem::path directory);

// Any thread. Removes prefix (spelled as it was registered); nothing when it is not registered.
void UnregisterShaderIncludePrefix(std::string_view prefix);

// Any thread. The table now, in registration order.
std::vector<ShaderIncludePrefix> ShaderIncludePrefixes();

// relativeName (a program source, relative to a shader root) through prefixes: the folder of the first prefix it starts with,
// joined with the rest of the name. Nullopt when no prefix matches, or the name is only the prefix.
std::optional<std::filesystem::path> ResolveShaderIncludePrefix(const std::filesystem::path& relativeName,
    std::span<const ShaderIncludePrefix> prefixes);

// For an include handler: requested is the path the compiler asks for, an include directory or the including file's folder
// joined with the #include's text. When it lies under one of bases (the include directories) and the part below that base
// starts with a prefix, the file in the prefix's folder. Nullopt otherwise, and the handler opens requested as before.
std::optional<std::filesystem::path> RedirectShaderInclude(const std::filesystem::path& requested,
    std::span<const std::filesystem::path> bases, std::span<const ShaderIncludePrefix> prefixes);

// What a persistent shader cache keeps instead of the whole table, so that a prefix no include of a shader starts with never
// invalidates the shader (ShaderIncludeTracker::NoteFact, ShaderVariantRequest::fact).
// The names of the facts that decide how RedirectShaderInclude reads `requested`: one per base it lies below, for the first folder
// of the part below the base.
std::vector<std::string> ShaderIncludePrefixFacts(const std::filesystem::path& requested, std::span<const std::filesystem::path> bases);

// A fact's value: the prefixes that start with its folder, and their directories. A directory under root counts by its path relative
// to root, as the store names files, so processes that run from different folders agree. Root may be empty.
std::string ShaderIncludePrefixFact(std::string_view name, std::span<const ShaderIncludePrefix> prefixes, const std::filesystem::path& root = {});

} // namespace org::services
