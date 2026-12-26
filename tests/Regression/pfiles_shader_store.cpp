// The shader store's cache folder with one of its files damaged: each index slot, each pack.
//
// Properties and their reasons (ORGModuleServices/ShaderStore.h):
//  - Resolve gives the shader the sources and flags ask for, whatever the cache holds: a damaged artifact is ArtifactInvalid and built
//    again, a damaged index slot is passed over ("a torn write fails the hash check, and the other slot is used");
//  - the store that ran on damaged files leaves a cache the next start reads right;
//  - no count in a file asks for memory the file cannot fill.
// One damaged file at a time; ORGShaderStoreTests damages single chosen bytes, here every field of the heads, every length class and random bytes.
// Mutation each would catch: a pack record's length taken before its hash is checked; the slot's hash over the payload without its size.

#include "pfiles_support.h"

#include <ORGModuleServices/ShaderStore.h>

#include <chrono>

using namespace pfiles;
using namespace org::services;

namespace {
constexpr int kVariants = 5;

// One include and the flags: the expected binary is known without the store.
class Build final : public ShaderVariantBuild {
public:
	Build(fs::path include, int variant) : _include(std::move(include)), _variant(variant) {}
	ShaderPreprocessOutput Preprocess(const std::string* root, ShaderIncludeTracker& includes) override
	{
		ShaderPreprocessOutput output;
		const std::string* included = includes.Open(_include);
		if (!root || !included) return output;
		output.text = *root + *included + "variant " + std::to_string(_variant);
		output.succeeded = true;
		return output;
	}
	ShaderCompileOutput Compile(const std::string*, const ShaderPreprocessOutput& preprocessed, ShaderIncludeTracker&) override
	{
		ShaderCompileOutput output;
		const std::string text = "compiled: " + preprocessed.text;
		output.binary.assign(reinterpret_cast<const std::byte*>(text.data()), reinterpret_cast<const std::byte*>(text.data()) + text.size());
		output.succeeded = true;
		return output;
	}

private:
	fs::path _include;
	int _variant;
};

struct Folders {
	fs::path data, cache;
	std::string root, include;
	std::string Expected(int variant) const { return "compiled: " + root + include + "variant " + std::to_string(variant); }
};

// Asks a new store for every variant; `hits` counts those it did not compile.
std::string ResolveAll(const Folders& folders, int& hits)
{
	ShaderStoreOptions options;
	options.sourceRoot = folders.data;
	options.cacheDirectory = folders.cache;
	options.saveInterval = std::chrono::milliseconds(0);
	ShaderStore store(options);
	hits = 0;
	for (int variant = 0; variant < kVariants; ++variant) {
		Build build(folders.data / "common.hlsli", variant);
		ShaderKeyBuilder config, key;
		config.Add(std::string_view("pfiles"));
		key.Add(config.Finish()).Add(static_cast<std::uint64_t>(variant));
		ShaderVariantRequest request;
		request.compileConfigKey = config.Finish();
		request.variantKey = key.Finish();
		request.format = 1;
		request.rootPath = folders.data / "root.hlsl";
		request.build = &build;
		const auto result = store.Resolve(request);
		if (result.outcome == ShaderStoreOutcome::Failed) return Format("variant %d failed: ", variant) + result.diagnostics;
		if (std::string_view(reinterpret_cast<const char*>(result.binary.data()), result.binary.size()) != folders.Expected(variant))
			return Format("another shader for variant %d (outcome %d)", variant, static_cast<int>(result.outcome));
		hits += result.outcome == ShaderStoreOutcome::Hit;
	}
	store.Flush();
	return {};
}

void Prepare(Context& context)
{
	Folders folders{ context.root / "data", context.root / "cache", "float4 root;\n", "" };
	for (int i = 0; i < 40; ++i) folders.include += "static const float k" + std::to_string(i) + " = " + std::to_string(context.random.Below(1000000)) + ";\n";
	WriteFile(folders.data / "root.hlsl", Bytes(folders.root.begin(), folders.root.end()));
	WriteFile(folders.data / "common.hlsli", Bytes(folders.include.begin(), folders.include.end()));
	int hits = 0;
	const std::string first = ResolveAll(folders, hits);
	if (!context.Control(first.empty() && hits == 0, "a new store compiles every variant " + first)) return;
	const std::string second = ResolveAll(folders, hits);
	if (!context.Control(second.empty() && hits == kVariants, "the next start hits every variant " + second)) return;

	// The cache as it is now. Files that hold nothing (an owner's lock) are left out.
	const auto files = std::make_shared<std::vector<std::pair<fs::path, Bytes>>>();
	for (const auto& entry : fs::recursive_directory_iterator(folders.cache))
		if (entry.is_regular_file() && entry.file_size() != 0) files->emplace_back(fs::relative(entry.path(), folders.cache), ReadFile(entry.path()));
	if (!context.Control(files->size() >= 2, Format("the cache has %zu files", files->size()))) return;
	for (std::size_t target = 0; target < files->size(); ++target) {
		const auto& [name, valid] = (*files)[target];
		context.AddDamaged("shader store, " + name.generic_string(), valid, 48, [folders, files, target](const Bytes& bytes, const Damage&) -> std::string {
			std::error_code ec;
			fs::remove_all(folders.cache, ec);
			for (std::size_t i = 0; i < files->size(); ++i)
				if (!WriteFile(folders.cache / (*files)[i].first, i == target ? bytes : (*files)[i].second)) return "a test file that cannot be written";
			int found = 0;
			if (const std::string wrong = ResolveAll(folders, found); !wrong.empty()) return wrong;
			if (const std::string wrong = ResolveAll(folders, found); !wrong.empty()) return "at the next start: " + wrong;
			return found == kVariants ? "" : Format("%d of %d hits at the next start after a repair", found, kVariants);
		});
	}
}
}

int main()
{
	return Main("pfiles_shader_store", { { "shader-store", Prepare } });
}
