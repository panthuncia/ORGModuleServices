#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// A persistent shader cache that knows nothing about any compiler, graphics API or host.
//
// A shader variant is valid when the files it read last time still have the same contents.
// File times are never used: each file is hashed once per generation, which costs about the
// same as asking for its time and cannot be fooled by touched or restored files.
//
// The lookup for one variant:
//  1. Find the variant's record. If its root and its files are unchanged, read its artifact.
//  2. Otherwise preprocess. If the preprocessed text gives a known artifact, use it. This covers
//     comment edits, inactive code, reverted edits and variants that compile to the same thing.
//  3. Otherwise compile, and save the result.
//
// The index only speeds up step 1. Losing it costs preprocessing, never a compile. Each save writes only the file lists that a
// variant's record uses, so edits do not make it grow: what older sources read is gone at the next start.
//
// Artifacts are zstd-compressed records appended to a few large pack files. The index says where each
// one is, and a start reads only what was appended after the last save, so a killed process loses
// nothing it finished writing. docs/development/shader-cache.md in Community Shaders has the layout.
//
// Startup evicts down to a size limit, least recently used first. A host that builds a known set of variants ahead of time
// protects them from that: BeginProtectedSet, the requests, CommitProtectedSet. The set is a list of artifact keys in its own
// files beside the index (protected.a and protected.b), which a build without this feature neither reads nor writes.
namespace org::services {

struct ShaderStoreHash {
    uint64_t high{};
    uint64_t low{};
    bool operator==(const ShaderStoreHash&) const = default;
    explicit operator bool() const noexcept { return high || low; }
    // 32 lowercase hex digits, high word first.
    std::string ToHex() const;
};

ShaderStoreHash HashShaderBytes(std::span<const std::byte> bytes) noexcept;
ShaderStoreHash HashShaderText(std::string_view text) noexcept;

// Builds a key from a list of fields. Each field is stored with its length, so
// {"A", "BC"} and {"AB", "C"} give different keys.
class ShaderKeyBuilder {
public:
    ShaderKeyBuilder();
    ~ShaderKeyBuilder();
    ShaderKeyBuilder(const ShaderKeyBuilder&) = delete;
    ShaderKeyBuilder& operator=(const ShaderKeyBuilder&) = delete;

    ShaderKeyBuilder& Add(std::string_view text) noexcept;
    ShaderKeyBuilder& Add(std::wstring_view text) noexcept;
    ShaderKeyBuilder& Add(uint64_t value) noexcept;
    ShaderKeyBuilder& Add(const ShaderStoreHash& value) noexcept;
    ShaderStoreHash Finish() const noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

// The text that decides whether two compiles match. Removes blank lines and line markers, in both
// the "#line N" form and the "# N" form. A debug build must not use this: its output embeds line numbers.
std::string CanonicalizePreprocessedText(std::string_view text);

// One source file as this generation sees it.
struct ShaderSourceFile {
    std::string logicalPath;
    bool exists{};
    ShaderStoreHash hash;
    std::shared_ptr<const std::string> bytes;
};

// What the compiler's include callback uses to read files. It records every path it is asked for,
// including paths that do not exist: adding such a file later can change the include's result.
class ShaderIncludeTracker {
public:
    virtual ~ShaderIncludeTracker() = default;
    // Returns the file's bytes, or null if the file does not exist. The bytes stay valid for the whole build.
    virtual const std::string* Open(const std::filesystem::path& path) = 0;
    // Something besides files that decided what was read, such as the folder a virtual include prefix names. The store keeps it
    // with the variant's files, and a later lookup asks ShaderVariantRequest::fact for its value again.
    virtual void NoteFact(std::string_view name, std::string_view value) { (void)name; (void)value; }
};

struct ShaderPreprocessOutput {
    bool succeeded{};
    bool transientFailure{};  // Out of memory and the like: do not remember this failure.
    std::string text;
    std::string diagnostics;
};

struct ShaderCompileOutput {
    bool succeeded{};
    bool transientFailure{};  // Out of memory and the like: do not remember this failure.
    std::vector<std::byte> binary;
    std::string diagnostics;
};

// What a host provides for one variant.
class ShaderVariantBuild {
public:
    virtual ~ShaderVariantBuild() = default;
    // root is the root file's bytes, or null if it does not exist.
    virtual ShaderPreprocessOutput Preprocess(const std::string* root, ShaderIncludeTracker& includes) = 0;
    virtual ShaderCompileOutput Compile(const std::string* root, const ShaderPreprocessOutput& preprocessed, ShaderIncludeTracker& includes) = 0;
};

struct ShaderVariantRequest {
    // Everything that identifies the variant, as the host builds it: backend, root name, entry point,
    // target, defines in order, final compiler arguments and flags, compiler identity.
    ShaderStoreHash variantKey;
    // The inputs that two variants must share to share an artifact: backend, entry point, target,
    // final arguments and flags except defines, include directories and the root name, compiler identity.
    ShaderStoreHash compileConfigKey;
    // Debug builds embed source text and line numbers, so every source change rebuilds them and they share nothing.
    bool debug{};
    uint8_t format{};  // Stored with the artifact and checked when it is read.
    // The root file. It is read through the snapshot unless rootBytes is given.
    std::filesystem::path rootPath;
    // For a root that was generated in memory (a rewritten source). Must stay valid during the call.
    std::span<const std::byte> rootBytes;
    bool hasRootBytes{};
    ShaderVariantBuild* build{};
    // The value now of a fact the variant's last build noted (ShaderIncludeTracker::NoteFact): the record is good only while
    // each is what it was. Needed when the build notes any. Called under the store's lock: it must not call the store.
    std::function<std::string(std::string_view name)> fact;
};

enum class ShaderStoreOutcome : uint8_t {
    Hit,       // The record was valid and its artifact was read.
    Absorbed,  // Inputs changed but an artifact for the same preprocessed text already existed.
    Compiled,
    Failed,
};

enum class ShaderStoreMiss : uint8_t {
    None,
    NoRecord,
    RootChanged,
    DependencyChanged,
    ArtifactInvalid,  // The artifact is missing, corrupt or has the wrong format.
    Disabled,         // Persistence is off.
    Count,
};

// One artifact on disk, for a host that reads it again when it needs it instead of keeping its bytes in memory. It names the
// record itself and keeps its pack file open, so RemoveArtifact, Clear and the end of the store do not take it away.
// Cheap to copy. Any thread may read it.
class ShaderStoreArtifact {
public:
    // Whether it names an artifact.
    explicit operator bool() const noexcept { return record_ != nullptr; }
    // Reads the file and decompresses. False if nothing is named, the read fails or the bytes fail their check.
    bool Read(std::vector<std::byte>& binary) const;

private:
    friend class ShaderStore;
    struct Record;
    std::shared_ptr<const Record> record_;
};

struct ShaderStoreResult {
    ShaderStoreOutcome outcome{ ShaderStoreOutcome::Failed };
    ShaderStoreMiss miss{ ShaderStoreMiss::None };
    bool failureFromCache{};  // A remembered failure: nothing ran.
    std::string changedFile;  // The first changed file, for ShaderStoreMiss::DependencyChanged.
    ShaderStoreHash compileKey;
    std::vector<std::byte> binary;
    ShaderStoreArtifact saved;  // Where binary is on disk. Names nothing when it was not saved.
    std::string diagnostics;
};

// Why a variant's artifact could not be read (ShaderStoreMiss::ArtifactInvalid).
enum class ShaderStoreArtifactFault : uint8_t {
    NoEntry,      // The table has no artifact for the compile key.
    Format,       // The artifact has another format.
    PackMissing,  // The artifact's pack is not open.
    RecordCheck,  // The record failed its read or its check.
    Decode,       // The record did not decode.
    Count,
};

struct ShaderStoreStats {
    uint64_t shippedHits{};  // Of hits: read from ShaderStoreOptions::shippedDirectory.
    uint64_t requests{}, hits{}, absorbed{}, compiled{}, failed{}, failuresFromCache{}, notSaved{}, preprocessed{};
    uint64_t sourceFilesRead{};
    std::array<uint64_t, static_cast<size_t>(ShaderStoreMiss::Count)> misses{};
    std::array<uint64_t, static_cast<size_t>(ShaderStoreArtifactFault::Count)> artifactFaults{};
    std::string firstChangedFile;
};

struct ShaderStoreIndexInfo {
    uint64_t variants{}, dependencySets{}, dependencyEntries{}, files{}, savedBytes{};
    // What startup found and did. artifactBytesAtStart counts the stored (compressed) records, which is what
    // maxBytes limits, with the protected ones, which it does not. overCapBytes is what stayed over maxBytes, protected
    // artifacts aside, because recent starts used it.
    uint64_t artifactsAtStart{}, artifactBytesAtStart{}, artifactsEvicted{}, overCapBytes{};
    // The pack files at startup: how many, their bytes on disk, and the artifacts found past the saved index,
    // which a killed process appended.
    uint64_t packsAtStart{}, packBytesAtStart{}, recoveredAtStart{};
    // Index entries dropped at startup because their pack is gone or ends before them, and the variant records
    // that pointed at an artifact the store no longer has and were removed with them.
    uint64_t droppedAtStart{}, orphanVariantsAtStart{};
    // Compaction at startup: the packs rewritten, the live bytes copied out of them, and the bytes freed.
    uint64_t packsCompacted{}, compactedBytes{}, reclaimedBytes{};
    // Startup time: reading the index, opening the packs and reading their unsaved tails, and eviction with compaction.
    uint64_t indexLoadMicroseconds{}, packScanMicroseconds{}, compactMicroseconds{};
    // The variants and artifacts of the shipped stores, zero without any.
    uint64_t shippedVariants{}, shippedArtifacts{};
    // The artifacts now: how many, their stored bytes, and their bytes before compression.
    uint64_t artifacts{}, storedBytes{}, rawBytes{};
    // The protected set now: its artifacts the store holds, their stored records' bytes (which maxBytes does not limit), and
    // its artifacts the store lacks (damaged, removed or evicted by a build without protected sets). A missing one is
    // protected again once a request rebuilds it.
    uint64_t protectedArtifacts{}, protectedBytes{}, protectedMissing{};
};

enum class ShaderStoreProtect : uint8_t {
    Replace,  // The collected artifacts become the protected set. The ones only the old set had are evictable again.
    Add,      // The collected artifacts join the protected set. Nothing leaves it.
};

enum class ShaderStoreProtectResult : uint8_t {
    Committed,
    NotCollecting,    // No BeginProtectedSet succeeded before this.
    Empty,            // No request gave an artifact.
    ArtifactMissing,  // The store no longer has a collected artifact, or could not write it (a full disk).
    WriteFailed,      // The index or the set could not be written.
};

struct ShaderStoreOptions {
    // Include paths are recorded relative to this folder, so moving the folder invalidates nothing.
    std::filesystem::path sourceRoot;
    std::filesystem::path cacheDirectory;
    // Stores made elsewhere and installed with the product, one in each subfolder of this one. They are only read: a variant this
    // store does not have is looked up there, in the subfolders' name order and under the same rules, before anything is
    // preprocessed or compiled. Empty or missing: none.
    std::filesystem::path shippedDirectory;
    // Evict down to this size at startup. Anything used in the last keepGenerations starts is kept even over this size:
    // evicting a live shader would rebuild it on every start. The protected set is kept too, and does not count towards this size.
    uint64_t maxBytes{ 4ull << 30 };
    uint32_t keepGenerations{ 3 };
    // How often a changed index is saved, through scheduleAfter. Zero saves only on Flush and in the destructor, for tests.
    std::chrono::milliseconds saveInterval{ 5000 };
    // The host's scheduler for the periodic save: runs the task once after the delay, on a thread that may block on a file
    // write, and returns false when it never will. Empty: the index is saved only on Flush and in the destructor. The store
    // starts no threads of its own.
    std::function<bool(std::chrono::milliseconds, std::function<void()>)> scheduleAfter;
    // False reads and writes nothing on disk except source files. Requests always build.
    bool persistent{ true };
    // Reads the cache but never writes, evicts or claims it, for tools that inspect a live game's cache.
    bool readOnly{};
    // A pack file is not appended past this size. A record larger than this gets a pack of its own.
    uint64_t packBytes{ 64ull << 20 };
    // The zstd level for new artifacts. Zero stores them uncompressed. Changing it needs no rebuild.
    int compressionLevel{ 9 };
};

class ShaderStore {
public:
    explicit ShaderStore(ShaderStoreOptions options);
    ~ShaderStore();
    ShaderStore(const ShaderStore&) = delete;
    ShaderStore& operator=(const ShaderStore&) = delete;

    // Safe to call from many threads.
    ShaderStoreResult Resolve(const ShaderVariantRequest& request);

    // Source files may have changed: forget the snapshot. Later requests validate against the new contents.
    void BeginGeneration();
    // Moves with BeginGeneration. A host's in-memory results are only good for one generation.
    uint64_t Generation() const;
    // Saves the index now if it changed. Call this when a batch of compiles ends.
    void Flush();

    // Starts collecting the artifact of every request that ends well from now on, hits included, on any thread. Call it before
    // the first request that must count: earlier ones do not. If a variant is requested again after its sources changed, only
    // its last artifact is collected. False, and nothing starts, while another collection runs or when this store may not
    // write (OwnsIndex).
    bool BeginProtectedSet();
    // Ends the collection and protects what it holds. Call it once every request of the batch has returned, and only if the
    // batch was complete: this is the host's statement that the set is whole. The change is all or nothing. On any result but
    // Committed, and if the process dies first, the protected set stays as it was. Either way the collection is over.
    ShaderStoreProtectResult CommitProtectedSet(ShaderStoreProtect mode);
    // Ends the collection and forgets it. The protected set stays as it was.
    void DiscardProtectedSet();

    // Calls fn with the absolute path of each file the variant read, for hot reload. False if there is no record.
    bool ForEachDependency(const ShaderStoreHash& variantKey, const std::function<void(const std::filesystem::path&)>& fn) const;

    ShaderStoreStats Stats() const;
    ShaderStoreIndexInfo IndexInfo() const;
    // One line for the log: what happened, and why anything was not a plain hit.
    std::string Summary() const;
    // False when another process owns this cache folder, or the store is read-only. Requests still work and
    // read what the owner saved, but nothing is written: new compiles count as "not saved".
    bool OwnsIndex() const noexcept;
    // Whether artifacts are kept on disk (ShaderStoreOptions::persistent), so a result built once can be read back later.
    bool Persistent() const noexcept;

    // How many artifacts the store holds, and the bytes its pack files take on disk.
    struct ArtifactUsage { uint64_t count{}, bytes{}; };
    ArtifactUsage MeasureArtifacts() const;
    // Reads one artifact by its compile key. False if it is missing, has another format or fails its check.
    bool ReadArtifact(const ShaderStoreHash& compileKey, uint8_t format, std::vector<std::byte>& binary) const;
    // Calls fn with each artifact the store holds, decompressed. Artifacts that fail their check are skipped.
    void ForEachArtifact(const std::function<void(const ShaderStoreHash& compileKey, uint8_t format, std::span<const std::byte> binary)>& fn) const;
    // Removes one artifact, for one the host could not use (a device rejected it). The next request builds it again.
    // Its bytes stay in the pack until compaction.
    void RemoveArtifact(const ShaderStoreHash& compileKey);
    // Removes every artifact, the index and the protected set. A running collection starts over.
    void Clear();
    // Removes only the variant records. The next start preprocesses but does not compile. The protected set stays.
    void ClearIndex();

private:
    friend class ShaderStoreArtifact;
    struct Impl;
    std::shared_ptr<Impl> impl_;  // shared with a periodic save while it runs
};

}  // namespace org::services
