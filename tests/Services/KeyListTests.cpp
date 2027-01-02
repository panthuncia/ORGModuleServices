#include <ORGModuleServices/KeyList.h>

#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

using namespace org::services;

namespace {

std::vector<std::function<void()>> g_saves;
unsigned g_warnings = 0;

KeyList::Desc DescOf(const std::filesystem::path& a_path, std::string a_version, std::size_t a_limit = 4096) {
    return { .path = a_path,
        .version = std::move(a_version),
        .limitPerTag = a_limit,
        .rename = [](const auto& a_from, const auto& a_to, std::error_code& a_error) { std::filesystem::rename(a_from, a_to, a_error); },
        .saveSoon = [](std::function<void()> a_save) { g_saves.push_back(std::move(a_save)); return true; },
        .log = [](const std::string&, bool a_warning) { g_warnings += a_warning ? 1u : 0u; } };
}

void RunSaves() {
    for (auto& save : std::exchange(g_saves, {})) {
        save();
    }
}

std::string TextOf(const std::filesystem::path& a_path) {
    std::ifstream in(a_path, std::ios::binary);
    return { std::istreambuf_iterator<char>(in), {} };
}

void Write(const std::filesystem::path& a_path, std::string_view a_text) {
    std::ofstream(a_path, std::ios::binary | std::ios::trunc) << a_text;
}

}  // namespace

int main() {
    const auto folder = std::filesystem::temp_directory_path() / "ORGKeyListTests";
    std::filesystem::remove_all(folder);
    const auto path = folder / "new" / "keys.txt";

    // Changes until the save runs share it, and the next session reads them.
    {
        KeyList list(DescOf(path, "# v1"));
        assert(g_saves.empty());
        list.Record("b", { 4294967295u });
        list.Record("a", { 1, 2 });
        list.Record("a", { 1, 2 });
        list.Record("a", { 3 });
        list.Forget("a", { 3 });
        list.Forget("c", { 3 });
        assert(g_saves.size() == 1);
        RunSaves();
        assert(TextOf(path) == "# v1\na\t1 2\nb\t4294967295\n");
    }
    assert((KeyList(DescOf(path, "# v1")).Keys() == KeyLines{ { "a", { { 1, 2 } } }, { "b", { { 4294967295u } } } }));

    // A file of another version is not read, and written anew.
    {
        KeyList list(DescOf(path, "# v2"));
        assert(list.Keys().empty());
        RunSaves();
        assert(TextOf(path) == "# v2\n");
    }

    // Without a version the first line is a key. Malformed lines are skipped.
    Write(path, "a\t1 2 \r\na\t\n\tx\na\t1x\na\t-1\na\t4294967296\nword\n\na\t5\n");
    const auto file = ReadKeyFile(path, {}, 4096);
    assert(!file.otherVersion && file.read == 2 && file.skipped == 6);
    assert((file.keys == KeyLines{ { "a", { { 1, 2 }, { 5 } } } }));
    assert(!ReadKeyFile(folder / "none.txt", "# v1", 1).otherVersion);

    // The limit is each tag's own, and logged once.
    {
        KeyList list(DescOf(path, {}, 1));
        assert(list.Keys().at("a").size() == 1);
        list.Record("a", { 1, 2 });
        assert(g_saves.empty() && g_warnings == 0);
        list.Record("a", { 7 });
        list.Record("a", { 8 });
        assert(g_saves.empty() && g_warnings == 1);
        list.Record("b", { 7 });
        assert(g_saves.size() == 1);
        g_saves.clear();
    }

    std::filesystem::remove_all(folder);
    std::cout << "KeyList tests passed\n";
}
