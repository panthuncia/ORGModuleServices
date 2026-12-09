#pragma once

// Named descriptor slots in HLSL. A shader names the resources it reads by logical name,
// ResourceDescriptorIndex(Scene::Camera) or OptionalResourceDescriptorIndex(Hair::Grid), and never by heap index. After DXC
// preprocesses a stage, the scanner parses it with tree-sitter, walks the call graph from the entry point (or from every
// [Shader("...")] function of a library), prunes the functions nothing reaches, collects the mandatory and optional names
// that remain, and rewrites each call to a root constant token (ResourceDescriptorIndex0, 1, ...): mandatory names first,
// then optional ones, each list sorted. The host binds the slot names in that order. When the parse is not clean the scanner
// falls back to a text scan of the unpruned source, which gives the same names and the same rewrite.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace org::services::slots {

// Part of every artifact key a host derives from the rewritten text: bump it when the rewrite changes.
// 3: namespace-qualified calls reach their definitions (a generated material program's functions were pruned).
inline constexpr uint32_t kSlotScanVersion = 3;

// What a host configures about the scan.
struct ScanOptions {
    // Name prefixes that must not survive the rewrite outside comments and strings, such as a host's "Builtin::". Finalizing
    // fails if one does: a symbolic name the shader used without ResourceDescriptorIndex(...) would otherwise compile into
    // an undeclared identifier far from its cause. Empty: no check.
    std::vector<std::string> leftoverPrefixes;
    // The token a slot's call is rewritten to, followed by the slot's index. The host's shader ABI declares the tokens
    // (one root constant each).
    std::string replacementPrefix = "ResourceDescriptorIndex";
};

struct ShaderPreprocessDiagnostics {
    bool parseSucceeded = false;
    uint32_t errorNodeCount = 0;
    std::vector<std::string> parseErrorSummaries;
    std::vector<std::string> discoveredFunctionDefinitions;
    std::vector<std::string> unnamedFunctionDefinitions;
    std::vector<std::string> unresolvedInternalCalls;
    bool safeToPrune = false;
    bool usedFallbackRewrite = false;
    bool pruningApplied = false;
    bool finalSourceValid = false;
    std::vector<std::string> notes;
};

// One stage's source after pruning, before the rewrite, with the slot names it uses (sorted, unique).
struct PreparedShaderSource {
    std::string sourceBeforeRewrite;
    std::vector<std::string> mandatoryIDs;
    std::vector<std::string> optionalIDs;
    std::unordered_set<std::string> originalDefinedFunctionNames;
    ShaderPreprocessDiagnostics diagnostics;
};

// An SM 6.8 library entry point.
struct ShaderEntryPointDesc {
    std::string functionName;          // e.g. "MyNode"
    std::string shaderAttribute;       // the value inside Shader("..."): "node", "compute", ...
    uint32_t functionStartByte = 0;    // the function_definition's start byte
    uint32_t functionEndByte = 0;      // and end byte
};

struct PreprocessedLibraryResult {
    std::vector<ShaderEntryPointDesc> entryPoints;
    // Sorted, for determinism.
    std::vector<std::string> mandatoryIDs;
    std::vector<std::string> optionalIDs;
    // Slot name -> replacement token (e.g. "ResourceDescriptorIndex7").
    std::unordered_map<std::string, std::string> replacementMap;
    // HashSlotList of mandatoryIDs followed by optionalIDs.
    uint64_t resourceIDsHash = 0;
    // The rewritten, pruned source.
    std::string finalSource;
    ShaderPreprocessDiagnostics diagnostics;
};

// A ResourceDescriptorIndex(...) or OptionalResourceDescriptorIndex(...) call found by the text scan.
struct ResourceDescriptorCallSite {
    uint32_t startByte = 0;
    uint32_t endByte = 0;
    bool isOptional = false;
    std::string identifier;
};

// The size without trailing NULs and SUB (0x1A) characters, which DXC's preprocessed output may end with.
size_t GetNormalizedShaderSourceSize(const char* source, size_t sourceSize);

bool IsValidUtf8(std::string_view bytes);

// Throws std::runtime_error("<label> is not valid UTF-8").
void ValidateUtf8OrThrow(std::string_view bytes, std::string_view label);

// The source without #line directives and with \n line endings, for content hashes that ignore line markers.
std::string CanonicalizePreprocessedShaderSourceForHash(const char* source, size_t sourceSize);

// Every slot call outside comments and strings, in source order.
std::vector<ResourceDescriptorCallSite> CollectResourceDescriptorCallsFromText(std::string_view source);

// The parse's health and the functions it found, without pruning or rewriting.
ShaderPreprocessDiagnostics AnalyzeShaderSourceCatalog(const char* source, size_t sourceSize);

// Prunes what rootFunctionNames do not reach (when the parse allows it) and collects the slot names left. Throws on an
// empty source, an empty root list or invalid UTF-8.
PreparedShaderSource PrepareShaderSourceForRoots(std::string_view preprocessedSource, const std::vector<std::string>& rootFunctionNames);

inline PreparedShaderSource PrepareShaderSourceForEntryPoint(std::string_view preprocessedSource, const std::string& entryPointName) {
    return PrepareShaderSourceForRoots(preprocessedSource, std::vector<std::string>{ entryPointName });
}

// Rewrites every slot call through replacementMap, which must name every collected identifier, and checks the result: no
// slot call and none of options.leftoverPrefixes left, and no call to a pruned function. options has no default on purpose:
// a host states its leftover prefixes.
std::string FinalizePreparedShaderSource(PreparedShaderSource& prepared, const std::unordered_map<std::string, std::string>& replacementMap,
    const ScanOptions& options);

// One line, for logs.
std::string FormatShaderPreprocessDiagnostics(const ShaderPreprocessDiagnostics& diagnostics);

// A whole SM 6.8 library: its [Shader("...")] entry points are the roots. Throws when it has none.
PreprocessedLibraryResult PreprocessShaderLibrary(std::string_view preprocessedSource, const ScanOptions& options = {});

// The tokens for a slot order: mandatory names first, then optional ones, numbered from zero.
std::unordered_map<std::string, std::string> BuildReplacementMap(const std::vector<std::string>& mandatoryIDs,
    const std::vector<std::string>& optionalIDs, const ScanOptions& options = {});

// A stable hash of a slot name list, lengths included.
uint64_t HashSlotList(const std::vector<std::string>& list);

} // namespace org::services::slots
