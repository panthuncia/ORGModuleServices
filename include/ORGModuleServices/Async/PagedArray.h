#pragma once

#include <ORGModuleServices/Async/PinnedVersions.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace org::async {

// An array that one owner changes and publishes in versions. A version is a list of pages. An edit copies the page it touches once per
// version, and the pages that no edit touched are shared. T is copied as bytes.
template <class T, std::size_t PageItems>
class PagedArray {
    static_assert(std::is_trivially_copyable_v<T> && PageItems && (PageItems & (PageItems - 1)) == 0);

    struct Page {
        std::array<T, PageItems> items;
    };

public:
    // What a version holds of the array: read it under a pin of the version.
    class View {
    public:
        const T& operator[](std::size_t a_at) const { return pages[a_at / PageItems]->items[a_at % PageItems]; }
        std::size_t size() const { return count; }

    private:
        friend class PagedArray;
        const Page* const* pages = nullptr;
        std::size_t count = 0;
    };

    PagedArray() = default;
    PagedArray(const PagedArray&) = delete;
    PagedArray& operator=(const PagedArray&) = delete;

    std::size_t size() const { return count; }
    const T& operator[](std::size_t a_at) const { return pages[a_at / PageItems].page->items[a_at % PageItems]; }

    // The item to write. Good until the next Grow or Seal.
    T& Edit(std::size_t a_at) {
        auto& held = pages[a_at / PageItems];
        if (!held.own) {
            auto* copy = Take(freePages);
            *copy = *held.page;
            replaced.pages.push_back(held.page);
            held = {copy, true};
            changed = true;
        }
        return held.page->items[a_at % PageItems];
    }

    // At least a_count items, in whole pages, the new ones a_value.
    void Grow(std::size_t a_count, const T& a_value) {
        while (pages.size() * PageItems < a_count) {
            auto* page = Take(freePages);
            page->items.fill(a_value);
            pages.push_back({page, true});
            changed = true;
        }
        count = pages.size() * PageItems;
    }

    bool Changed() const { return changed; }

    // The array as it is now, for a version. What the version before had alone waits for Published.
    View Seal() {
        if (changed) {
            if (!list.empty())
                replaced.lists.push_back(std::move(list));
            if (!freeLists.empty()) {
                list = std::move(freeLists.back());
                freeLists.pop_back();
            }
            list.clear();
            list.reserve(pages.size());
            for (auto& held : pages) {
                held.own = false;
                list.push_back(held.page);
            }
            changed = false;
        }
        // An edit from here on replaces pages of the version this is for, which go with the version after it.
        sealed.pages.insert(sealed.pages.end(), replaced.pages.begin(), replaced.pages.end());
        for (auto& old : replaced.lists)
            sealed.lists.push_back(std::move(old));
        replaced = {};
        View view;
        view.pages = list.data();
        view.count = count;
        return view;
    }

    // After the version with the sealed view was published: a_epoch is what its Publish returned.
    void Published(std::uint64_t a_epoch) {
        if (!sealed.pages.empty() || !sealed.lists.empty())
            retired.Add(a_epoch, std::exchange(sealed, {}));
        retired.Collect([&](Old&& a_old) {
            freePages.insert(freePages.end(), a_old.pages.begin(), a_old.pages.end());
            for (auto& old : a_old.lists)
                freeLists.push_back(std::move(old));
        });
    }

    struct Memory {
        std::size_t pages = 0;     // all there are
        std::size_t current = 0;   // the newest version's
        std::size_t bytes = 0;     // of all pages, and the newest list
    };
    Memory Uses() const { return {owned.size(), pages.size(), owned.size() * sizeof(Page) + pages.size() * sizeof(void*)}; }

private:
    struct Held {
        Page* page = nullptr;
        bool own = false;  // made since the last Seal: no version has it
    };
    struct Old {
        std::vector<Page*> pages;
        std::vector<std::vector<const Page*>> lists;
    };
    Page* Take(std::vector<Page*>& a_free) {
        if (!a_free.empty()) {
            auto* page = a_free.back();
            a_free.pop_back();
            return page;
        }
        owned.push_back(std::make_unique<Page>());
        return owned.back().get();
    }

    std::vector<std::unique_ptr<Page>> owned;
    std::vector<Held> pages;
    std::size_t count = 0;
    bool changed = false;
    std::vector<const Page*> list;  // the last sealed version's
    Old replaced;                   // since the last Seal
    Old sealed;                     // by the version that Published comes for
    std::vector<Page*> freePages;
    std::vector<std::vector<const Page*>> freeLists;
    Retired<Old> retired;
};

} // namespace org::async
