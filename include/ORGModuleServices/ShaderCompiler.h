#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <system_error>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ORGModuleServices/Programs/ShaderIncludePrefixes.h>
#include <ORGModuleServices/ServiceExecutor.h>
#include <ORGModuleServices/ShaderStore.h>

namespace org::services {

enum class ShaderBinaryFormat : uint8_t { Dxil, Spirv };

struct ShaderDefine { std::wstring name; std::wstring value; };

// What a source transform's rewrite returns.
struct ShaderTransformOutput {
    bool succeeded{};
    std::string text;         // the source to compile
    std::string diagnostics;  // why it failed
};

// A host's rewrite of a request's source between DXC's preprocess and its compile. The compiler preprocesses prologue and
// then the request's source with the request's arguments, hands the text to rewrite, and compiles what it returns with the
// same arguments. The rewritten text is kept in the store (format kTransformedSourceFormat), so a warm start skips the
// preprocess and the rewrite. Its key is the identity, the compiler and the request's arguments; the compile's own key does
// not change, so a host that moves an equivalent rewrite here keeps its compiled artifacts.
struct ShaderSourceTransform {
    // Everything the rewrite's output depends on besides the preprocessed text: its code (ModuleBuildIdentity of the module
    // that holds it, or a version) and its options. Equal identities must rewrite equal text equally.
    std::string identity;
    // Text placed before the request's source, such as an include whose declarations the rewrite reads.
    std::string prologue;
    // Called on the compile's thread, at most once per kept text. The preprocessed text in, the text to compile out.
    std::function<ShaderTransformOutput(std::string_view preprocessed)> rewrite;
};

// The store's format tag of a transform's kept text. DXIL and SPIR-V are ShaderBinaryFormat's values; a host's own
// artifacts in a shared store take other values.
inline constexpr uint8_t kTransformedSourceFormat = 3;

// The build identity of the loaded module that holds a_address (a DLL or the executable): its link time, image size and
// checksum on Windows, its file's hash elsewhere. Copying the module elsewhere keeps it. Empty when there is no such module.
std::string ModuleBuildIdentity(const void* a_address);

struct ShaderCompileRequest {
    std::string sourceName;  // UTF-8 (PathText.h).
    std::span<const std::byte> source;
    std::wstring entryPoint;
    std::wstring target;
    std::vector<ShaderDefine> defines;
    std::vector<std::wstring> arguments;
	std::vector<std::filesystem::path> includeDirectories;
    // Virtual include prefixes (ShaderIncludePrefixes.h): an include whose path below one of includeDirectories starts with a
    // prefix is read from the prefix's folder. A kept result depends on the prefixes its includes start with, not on the others.
    // Empty: includes resolve as before.
    std::vector<ShaderIncludePrefix> includePrefixes;
    ShaderBinaryFormat format{ ShaderBinaryFormat::Dxil };
    // DXC -HV: 2018 keeps the pre-2021 semantics (vector ternaries, ...) that FXC-era sources rely on.
    std::wstring languageVersion{ L"2021" };
    // Source-level debug info: embedded PDB for DXIL, OpSource/OpLine for SPIR-V, with
    // every source file's text embedded. sourceName is the file name the debug info and diagnostics refer to.
    bool debugInfo{};
    bool warningsAsErrors{ true };
    // Whether the compiler keeps the result in memory for later requests. A host with its own cache of thousands of variants says no.
    bool keepInMemory{ true };
    // Rewrites the preprocessed source before it compiles. Null compiles the source as it is.
    std::shared_ptr<const ShaderSourceTransform> transform;
    // Set once the requester no longer needs the result. A queued compile whose requesters all set theirs does not run, and completes
    // with an artifact that has no binary. Null: the result is always needed.
    std::shared_ptr<const std::atomic<bool>> abandoned;
    // The compile replaces a result still in use (a reload's), so it goes to the background submitter (Configure). A request without
    // this for the same result moves it ahead.
    bool background{};
};

struct ShaderArtifact {
    uint64_t key{};
    ShaderBinaryFormat format{};
    std::vector<std::byte> binary;
    std::string diagnostics;
    // What this library found worth a warning in the compiled code (ComputeLocalArrayWarning, ShaderReflection.h). Only from the
    // request that really compiled it: empty when fromCache is set. The artifact is good either way.
    std::string warning;
    bool fromCache{};
    ShaderStoreHash variantKey;  // The store's record, whose dependencies are the files this read.
    ShaderStoreArtifact saved;   // Reads binary from the store again. Names nothing when the store did not save it.
    explicit operator bool() const noexcept { return !binary.empty(); }
};

class ShaderCompiler {
public:
    using Submit = ServiceSubmit;
    // Receives the artifact of a CompileAsync call. A failure is an artifact without a binary whose diagnostics say why
    // (an exception thrown by the compile is also delivered this way, while the future rethrows it).
    using CompletionCallback = std::function<void(const ShaderArtifact&)>;

    // compilerDirectory: load dxcompiler.dll and dxil.dll from there. Otherwise the loader's search
    // order applies, then the directory of the module this library is linked into. In-process
    // hosts (game plugins) should pass it: another dxcompiler.dll, possibly without SPIR-V support,
    // may already be loaded by basename.
    // store: the persistent cache, for a host that shares one with other compilers. Without one the compiler makes its own in
    // cacheDirectory, with source paths relative to the working directory. An empty cacheDirectory means nothing is saved.
    explicit ShaderCompiler(std::filesystem::path cacheDirectory = {}, std::filesystem::path compilerDirectory = {}, std::shared_ptr<ShaderStore> store = {});
    ~ShaderCompiler();
    ShaderCompiler(ShaderCompiler&&) noexcept;
    ShaderCompiler& operator=(ShaderCompiler&&) noexcept;
    ShaderCompiler(const ShaderCompiler&) = delete;
    ShaderCompiler& operator=(const ShaderCompiler&) = delete;

    bool Available() const noexcept;
    // Identifies this request's result in memory. Only good for the store's current generation.
    uint64_t BuildKey(const ShaderCompileRequest& request) const noexcept;
    // The persistent cache, for its statistics and for starting a new generation when source files may have changed.
    ShaderStore& Store() const noexcept;
    std::shared_future<ShaderArtifact> CompileAsync(ShaderCompileRequest request);
    // As above, and invokes onComplete exactly once with the artifact, after it is available through the returned
    // future, never while the compiler holds a lock of its own (it may call back into the compiler):
    // - a memory-cache hit: at once, on the calling thread, and no work is submitted;
    // - joining a request already in flight for the same key: on the thread that completes that request, or at once on
    //   the calling thread when it has already completed;
    // - otherwise: on the thread that runs the compile (the submitter's, see Configure); a refused submission
    //   completes at once on the calling thread with an error artifact.
    std::shared_future<ShaderArtifact> CompileAsync(ShaderCompileRequest request, CompletionCallback onComplete);
    // Synchronous: blocks on CompileAsync. Never call it from a thread the configured submitter needs in order to run
    // the compile (for example the thread that drains a manual queue).
    ShaderArtifact Compile(ShaderCompileRequest request);
    // Synchronous, on the calling thread: a compile this call starts runs here, not through the submitter, and so does one
    // still queued for the same key. One already running is waited for. For a host thread that should not hand its work to the configured submitter.
    ShaderArtifact CompileHere(ShaderCompileRequest request);
    // DXC's preprocessor (-P) over the request, on the calling thread: the text a host scans before it compiles (named
    // slots, ShaderSlots.h). Neither the store nor the memory cache takes part, and includes are read from disk through the
    // request's include directories and prefixes. Fails, with diagnostics, without a compiler.
    ShaderPreprocessOutput Preprocess(const ShaderCompileRequest& request);
    // Installs the executor every compile is submitted to; empty (the default) refuses every compile. background: the one for
    // requests marked background; empty: the same one.
    // Setup: call before the compiler is shared with other threads. Requests submitted earlier keep their executor.
    // Queued compiles keep the compiler's internals alive, so destroying the ShaderCompiler before they run is safe.
    void Configure(Submit submit, Submit background = {});
    // Looks at every result with a binary before it is returned: one just compiled and one from the store. A memory-cache hit
    // was looked at when it was made. Runs on the compile's thread with no lock held. request is what DXC compiled: after a
    // transform, the rewritten source and no transform. The inspector may compile a changed request with CompileHere, for
    // example with debugInfo, and that result is inspected too.
    using Inspector = std::function<void(const ShaderCompileRequest& request, const ShaderArtifact& artifact)>;
    // Setup: call before the compiler is shared with other threads. Empty (the default) inspects nothing.
    void Inspect(Inspector inspector);
    void ClearMemoryCache();

private:
    // CompileAsync's body. onCaller: an owned compile runs on this thread.
    std::shared_future<ShaderArtifact> Start(ShaderCompileRequest request, CompletionCallback onComplete, bool onCaller);

    class Impl;
    std::shared_ptr<Impl> impl_; // shared with the compiles in flight
};

}
