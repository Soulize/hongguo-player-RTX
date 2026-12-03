#pragma once
#include <string>
#include <string_view>

struct HgRtxRecipe {
    std::string_view boot, settings, quick, defaults;
};
struct HgRtxBindings {
    std::string prefs, element, directives, checkbox;
};
bool HgRtxFrontendEntry(const std::string& html, std::string& path, std::size_t& insert,
    std::string& reason);
bool HgRtxFrontendPatch(const std::string& source, const HgRtxRecipe& recipe,
    std::string& output, HgRtxBindings& bindings, std::string& reason);
