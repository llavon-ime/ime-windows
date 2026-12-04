#include "tsf/candidateListUI.hpp"

#include <cstdio>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<std::wstring> candidates(UINT count) {
    std::vector<std::wstring> result;
    result.reserve(count);
    for (UINT index = 0; index < count; ++index) {
        result.push_back(L"candidate " + std::to_wstring(index));
    }
    return result;
}

void expect_selection(tsf::CandidateListUIElement& element, UINT expected) {
    UINT selection = 0;
    UINT page = 0;
    require(SUCCEEDED(element.GetSelection(&selection)), "GetSelection failed");
    require(SUCCEEDED(element.GetCurrentPage(&page)), "GetCurrentPage failed");
    require(selection == expected, "Unexpected candidate selection");
    require(page == expected / 9, "Current page does not match the selected candidate");
}

void press(tsf::CandidateListUIElement& element, WPARAM key) {
    require(element.handle_key(key) == tsf::CandidateKeyResult::navigated, "Navigation key was not handled");
}

void expanded_navigation() {
    // Cover full and partial columns, single-column expansion, and transitions
    // beyond the four columns visible at once. Keep the UI hidden to avoid IPC.
    for (const UINT count : {1u, 8u, 9u, 10u, 18u, 19u, 36u, 37u, 47u}) {
        auto element = winrt::make_self<tsf::CandidateListUIElement>();
        element->update(candidates(count), {});
        element->expand();
        for (UINT cycle = 0; cycle < 2; ++cycle) {
            for (UINT index = 0; index < count; ++index) {
                expect_selection(*element, index);
                press(*element, VK_DOWN);
                require(element->is_expanded(), "Down collapsed the candidate list");
            }
        }
        expect_selection(*element, 0);
    }
}

void collapsed_navigation() {
    auto element = winrt::make_self<tsf::CandidateListUIElement>();
    element->update(candidates(20), {});
    for (const UINT begin : {0u, 9u, 18u}) {
        require(SUCCEEDED(element->SetSelection(begin)), "SetSelection failed");
        const UINT end = std::min(begin + 9, 20u);
        for (UINT index = begin; index < end; ++index) {
            expect_selection(*element, index);
            press(*element, VK_DOWN);
        }
        expect_selection(*element, begin);
        require(!element->is_expanded(), "Down expanded the collapsed candidate list");
    }
}

void navigation_after_crossing() {
    auto element = winrt::make_self<tsf::CandidateListUIElement>();
    element->update(candidates(47), {});
    element->expand();
    require(SUCCEEDED(element->SetSelection(8)), "SetSelection failed");
    press(*element, VK_DOWN);
    expect_selection(*element, 9);

    // Other navigation keeps its existing page-based behavior.
    press(*element, VK_UP);
    expect_selection(*element, 17);
    press(*element, VK_DOWN);
    expect_selection(*element, 18);
    press(*element, VK_RIGHT);
    expect_selection(*element, 27);
    press(*element, VK_LEFT);
    expect_selection(*element, 18);
    press(*element, VK_NEXT);
    expect_selection(*element, 27);
    press(*element, VK_PRIOR);
    expect_selection(*element, 18);

    press(*element, VK_TAB);
    require(!element->is_expanded(), "Tab did not collapse the candidate list");
    require(SUCCEEDED(element->SetSelection(26)), "SetSelection failed");
    press(*element, VK_DOWN);
    expect_selection(*element, 18);
    press(*element, VK_TAB);
    require(element->is_expanded(), "Tab did not expand the candidate list");
    require(SUCCEEDED(element->SetSelection(26)), "SetSelection failed");
    press(*element, VK_DOWN);
    expect_selection(*element, 27);

    press(*element, VK_END);
    expect_selection(*element, 46);
    press(*element, VK_DOWN);
    expect_selection(*element, 0);
    press(*element, VK_HOME);
    expect_selection(*element, 0);
}

void finalize_after_crossing() {
    for (const WPARAM key : {WPARAM{'2'}, WPARAM{VK_NUMPAD2}, WPARAM{VK_RETURN}, WPARAM{VK_SPACE}}) {
        auto element = winrt::make_self<tsf::CandidateListUIElement>();
        const auto items = candidates(47);
        std::wstring finalized;
        element->update(items, [&](std::wstring word) { finalized = std::move(word); });
        element->expand();
        require(SUCCEEDED(element->SetSelection(35)), "SetSelection failed");
        press(*element, VK_DOWN);
        expect_selection(*element, 36);
        require(element->handle_key(key) == tsf::CandidateKeyResult::finalized, "Candidate was not finalized");
        const UINT expected = (key == '2' || key == VK_NUMPAD2) ? 37 : 36;
        require(finalized == items[expected], "Finalized candidate belongs to the wrong column");
    }
}

void empty_and_reset() {
    auto element = winrt::make_self<tsf::CandidateListUIElement>();
    element->update({}, {});
    for (const bool expanded : {false, true}) {
        if (expanded) element->expand();
        require(element->handle_key(VK_DOWN) == tsf::CandidateKeyResult::not_handled,
                "Empty candidate list handled Down");
        expect_selection(*element, 0);
    }
    element->update(candidates(20), {});
    element->expand();
    require(SUCCEEDED(element->SetSelection(17)), "SetSelection failed");
    press(*element, VK_DOWN);
    expect_selection(*element, 18);
    element->update(candidates(2), {});
    require(!element->is_expanded(), "Updating candidates did not reset expansion");
    expect_selection(*element, 0);
    press(*element, VK_DOWN);
    press(*element, VK_DOWN);
    expect_selection(*element, 0);
}

}  // namespace

int main() {
    try {
        expanded_navigation();
        collapsed_navigation();
        navigation_after_crossing();
        finalize_after_crossing();
        empty_and_reset();
        std::puts("candidate navigation: ok");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
