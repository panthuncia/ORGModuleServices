#pragma once

// Text passes over .fx source, run before the parse: stringify macros and #line stripping. A host that also compiles the
// same text with FX11 can run them there too. std only, so the offline check (tests/Fx/FxParseCheck.cpp) runs them.

#include <string>
#include <string_view>
#include <vector>

namespace org::services::fx::SourceText {
/**
	 * @brief Removes stringify macro definitions (`#define NAME(x) #x`) and returns their names. Each removed line becomes a
	 * blank line, so line numbers stay the same. D3DPreprocess has no `#` operator: ExpandStringifyMacros replaces the calls.
	 */
void StripStringifyDefines(std::string& a_source, std::vector<std::string>& a_macroNames);

/**
	 * @brief Replaces each call of the named macros with its argument as a string literal. The spaces D3DPreprocess puts
	 * between tokens are collapsed the way ENB's own `#x` would write them ("| -" to "|-", " . " to ".").
	 */
void ExpandStringifyMacros(std::string& a_source, const std::vector<std::string>& a_macroNames);

/** @brief Replaces `#line` directives with blank lines. */
void StripLineDirectives(std::string& a_source);

/** @brief True if the source is a KIEFX-encrypted ENB Extender preset (no readable source). */
bool IsEncrypted(std::string_view a_source);
}
