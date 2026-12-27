#pragma once

// The FX compiler's DXC rewrites: preset code that FXC compiles and DXC rejects, rewritten into equivalent code both accept.
// std only in this header; the implementation parses with tree-sitter's HLSL grammar (the host's tree-sitter-hlsl checkout).
// Design: docs/fx.md, "DXC rewrites".
//
// The rewrites work on preprocessed text without #line directives (what Parse reads), so they see code after macro
// expansion and do not depend on spacing or line endings. They never add or remove a line, so line numbers in Parse's and
// DXC's messages still match the preset text. Each one changes only code it fully understands; anything else is left as it
// is, with an Info diagnostic, and DXC's error then names the construct.
//
// 1. A class or struct declared inside a function whose static methods read the function's parameters or earlier locals
//    (NAT's MultiLUT_T: func_t::run reads color and dni). DXC: "reference to local variable declared in enclosing function".
//    The values a method reads become extra parameters of the method, and every Class::method(...) call in the function
//    passes them.
// 2. A local brace initializer of a struct that holds a texture or sampler (NAT's Texture2DAtlas r = {t, k};). DXC:
//    "initializer for type '...' unimplemented". It becomes a declaration and one assignment per member, on the same line.
// 3. A local or out parameter that starts without a value (float3 sum; for (...) sum += ...). Neither compiler complains. FXC
//    starts it at zero, DXC leaves it undefined, and the GPU then reads what its register held. It gets "= (float3)0", an out
//    parameter an assignment at the function's start. Types that are or hold a texture or sampler are left alone.

#include <ORGModuleServices/Fx/FxModel.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace org::services::fx {
/** @brief The rewritten text, what was rewritten and what was left alone. */
struct DxcRewrite {
    std::string text;
    std::uint32_t capturesRewritten = 0;      // local-class methods given their enclosing values as parameters
    std::uint32_t initializersRewritten = 0;  // brace initializers turned into member assignments
    std::uint32_t valuesZeroed = 0;           // locals and out parameters given a zero to start with
    std::vector<Diagnostic> diagnostics;      // Info: each rewrite and each construct left alone, with its line

    std::uint32_t Count() const { return capturesRewritten + initializersRewritten + valuesZeroed; }
};

/** @brief Rewrites a_text's FXC-only constructs (see above). Text that needs nothing comes back unchanged. */
DxcRewrite RewriteForDxc(std::string_view a_text);
}
