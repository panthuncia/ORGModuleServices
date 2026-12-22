#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <system_error>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <ORGModuleServices/Programs/ShaderIncludePrefixes.h>
#include <ORGModuleServices/ServiceExecutor.h>
#include <ORGModuleServices/ShaderStore.h>

namespace org::services {

enum class ShaderBinaryFormat : uint8_t { Dxil, Spirv };

struct ShaderDefine { std::wstring name; std::wstring value; };

struct ShaderCompileRequest {
    std::string sourceName;
    std::span<const std::byte> source;
    std::wstring entryPoint;
    std::wstring target;
    std::vector<ShaderDefine> defines;
    std::vector<std::wstring> arguments;
	std::vector<std::filesystem::path> includeDirectories;
    // Virtual include prefixes (ShaderIncludePrefixes.h): an include whose path below one of includeDirectories starts with a
    // prefix is read from the prefix's folder. Part of the artifact key when not empty. Empty: includes resolve as before.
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
    // Synchronous, on the calling thread: a compile this call starts runs here, not through the submitter. One already in
    // flight for the same key is waited for. For a host thread that should not hand its work to the configured submitter.
    ShaderArtifact CompileHere(ShaderCompileRequest request);
    // DXC's preprocessor (-P) over the request, on the calling thread: the text a host scans before it compiles (named
    // slots, ShaderSlots.h). Neither the store nor the memory cache takes part, and includes are read from disk through the
    // request's include directories and prefixes. Fails, with diagnostics, without a compiler.
    ShaderPreprocessOutput Preprocess(const ShaderCompileRequest& request);
    // Installs the executor every compile is submitted to; empty (the default) refuses every compile.
    // Setup: call before the compiler is shared with other threads. Requests submitted earlier keep their executor.
    // Queued compiles keep the compiler's internals alive, so destroying the ShaderCompiler before they run is safe.
    void Configure(Submit submit);
    void ClearMemoryCache();

private:
    // CompileAsync's body. onCaller: an owned compile runs on this thread.
    std::shared_future<ShaderArtifact> Start(ShaderCompileRequest request, CompletionCallback onComplete, bool onCaller);

    class Impl;
    std::shared_ptr<Impl> impl_; // shared with the compiles in flight
};

}
