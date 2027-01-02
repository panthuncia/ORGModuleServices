# The FX compiler

`include/ORGModuleServices/Fx/` (`org::services::fx`, target `ORGModuleServices::Fx`) reads FX11-style `.fx` effects
(`technique11`, `fxgroup`, state blocks, annotated globals) and turns them into what a render graph runs: HLSL that DXC
compiles for BasicRHI's bindless ABI, one source per pass, and the uniform values FX11 would hold. It needs no D3D11 device
and no FX11. Community Shaders runs ENB-style presets with it (its Effects11 feature, `ORGFxRuntime`), and the extension
API notes there list it as a candidate for plugins that hand in their own `.fx` files.

```
preprocessed text (the host runs D3DPreprocess, its own text patches, SourceText's passes)
  ──RewriteForDxc──> the same text, FXC-only constructs rewritten
  ──Parse──> EffectDesc (techniques, passes, globals, states, functions, structs, annotations, constant buffer layout)
  ──Values──> the constant buffers' bytes, which the host writes and copies into each pass's region
  ──LowerEffect, LowerPass──> one HLSL source per pass (bindless prologue + original body + entry wrappers)
  ──DXC (the host's program builds)──> pipelines
```

| File                   | What                                                                             | Depends on  |
| ---------------------- | -------------------------------------------------------------------------------- | ----------- |
| `FxModel.h`            | The data model.                                                                  | std only    |
| `FxParser.h`           | Tokenizer, parser, constant evaluator, technique chains, FXC's constant packing. | std only    |
| `FxSourceText.h`       | Text passes run before the parse: stringify macros, `#line` stripping.            | std only    |
| `FxRewrite.h`          | DXC rewrites of FXC-only code.                                                    | tree-sitter |
| `FxLower.h`            | Model + text to DXC sources, one per pass.                                        | std only    |
| `FxValues.h`           | The uniform values, laid out as FXC packs them.                                   | std only    |

The target links the host's tree-sitter runtime (`unofficial::tree-sitter::tree-sitter`, the vcpkg port's name, or a
target of that name the host makes before adding this project) and compiles the HLSL grammar from
`ORG_MODULE_SERVICES_TREE_SITTER_HLSL_DIR`, as the shader-slot scanner does. `ORG_MODULE_SERVICES_FX=OFF` leaves it out.

## The language

What the parser accepts is what ENB presets use, plus the rest of the FX11 syntax so that an effect using it gets a clear
message rather than a silent miscompile:

- `technique`, `technique10`, `technique11` and `fxgroup`, with annotations; passes with annotations and their state calls
  (`SetVertexShader`, `SetPixelShader`, `SetGeometryShader`, `SetHullShader`, `SetDomainShader`, `SetComputeShader`,
  `SetBlendState(name, factor, mask)`, `SetDepthStencilState(name, ref)`, `SetRasterizerState`), and the FX9/10 assignment
  form (`VertexShader = compile vs_3_0 VS();`, render-state keys kept raw).
- Shader bindings: `CompileShader(profile, Entry(args))`, `NULL`, the name of a global shader variable or an element of a
  shader array. Arguments bind to the entry's `uniform` parameters in order (the rest take their default values) and are kept
  as text and classified (literal, global resource, expression).
- Shader arrays (`PixelShader Blurs[2] = { CompileShader(...), NULL };`, also `[]`) and blend, depth-stencil and rasterizer
  state arrays (`BlendState Blends[2] { {...}, {...} };`). A pass indexes them by FX11's rules: a constant expression inside the
  array, or a single `uint` uniform. FXC turns any other index (an `int` uniform, arithmetic on a uniform) into an expression,
  which Effects11 refuses to load, so the parser reports an error.
- State objects: `SamplerState`, `SamplerComparisonState`, `BlendState`, `DepthStencilState`, `RasterizerState`, with
  indexed keys (`BlendEnable[0]`). Samplers are decoded into `SamplerDesc`; the other three into typed descs for the keys
  D3D11 defines; unknown keys are kept raw and reported.
- Global variables: storage modifiers, type (scalar, vector, matrix, struct, `string`, resource or sampler with an optional
  template argument), array size, semantic or register, annotations, initializer. A small constant evaluator handles
  literals, `true`/`false`, brace lists, constructors such as `float3(...)`, unary and binary arithmetic and earlier
  `static const` scalars; integers divide as HLSL's do. An initializer it cannot evaluate, or one nested more than 128 deep,
  keeps its text. An array declared `[]` takes its size from it.
- Functions, structs and classes (data members only), `cbuffer`/`tbuffer`, `typedef`.

Input is the preprocessed text; a leftover `#` line is skipped, so raw source without macros also parses. The parser never
throws: an unknown construct at global scope is skipped to the next `;` or balanced `}` with a warning. Diagnostics carry
the line of the parsed text.

## Parser (`Parse`)

After parsing, the model gains:

- **Technique chains**, by ENB's rule: a technique whose name is a base name plus digits joins the base's chain when the
  base came first; a named fxgroup is one chain.
- **Unset stages**: a pass that sets no vertex or pixel shader gets the one of the pass before it in its technique, which FX11 leaves
  bound. A first pass needs both; what an earlier technique or the host bound does not count.
- **Entry resolution**: each pass stage resolves its entry by name and argument count among overloads and maps the arguments
  onto the `uniform` parameters; mismatches are diagnostics.
- **Constant buffer layout**: FXC's packing (16-byte rows, no straddling, arrays and structs start rows) for `$Globals` and
  each cbuffer.
- **Default values** (`BuildDefaultValues`): each evaluated initializer at its offset, as FXC writes it. FXC stores `true`
  as `0xFFFFFFFF`, and reads a global matrix's initializer list column by column whatever the constructor says.

Annotation text is what FX11's reflection would give: a string's value (adjacent literals joined), an int as `%d`, a float
as `std::to_string` writes it, a bool as `1` or `0`.

## Values (`Values`, `ValueRef`)

`Values` holds one byte image per constant buffer, filled by `BuildDefaultValues`. `Find(name)` gives a `ValueRef` for a
non-static numeric or struct global; anything else (a static, a resource, a string) gives an invalid ref, whose calls fail,
as FX11's invalid variable does. The accessors follow FX11's (`EffectVariable.inl`):

- A scalar access (`SetFloat`, `GetInt`, ...) needs a scalar or an array of scalars, and reads or writes element 0. A vector
  access (`SetFloatVector`) needs a vector and covers its components.
- Conversions are `CopyScalarValue`'s: a bool is stored as `-1` or `0`, a float written to an int truncates, an int or bool
  read as a float is `1.0`/`0.0`.
- `SetRawValue` copies what fits in the variable and returns false when it had to drop bytes. FX11's release build checks no
  bound and writes them into the next variables.

A pass's region is a copy of the buffers at the offsets `LoweredEffect::regions` gives, so a host writes values through
`Values` and copies whole buffers each frame.

## Lowering (`LowerEffect`, `LowerPass`)

`LowerEffect` makes the effect's body once; `LowerPass` appends one pass's entry wrappers, giving one source per pass with
entries `OrgFxVS` and `OrgFxPS`. Passes with the same shaders give the same text, so a content-addressed shader store
dedupes them.

1. **Replace in place.** Each uniform global's statement becomes a `static` of the same type loaded from the values buffer;
   each texture and sampler becomes a `static` taken from the descriptor heaps. In place, so a uniform of a struct type still
   follows its struct. Techniques, groups, state objects, `string` and shader globals, and annotations on kept statics are
   blanked. Newlines are kept and a `#line 1` follows the prologue, so DXC's messages give lines of the preprocessed text.
   Function bodies, structs, classes and `static` globals stay byte for byte.
2. **Prologue (bindless ABI).** The push block (`cbuffer OrgFxBindings : register(b0)`, `uint4 OrgFxPush[]`,
   `LoweredEffect::PushWords()` words) holds the heap index of a raw buffer, this pass's byte offset in it, then the heap
   indices at the words `LayoutPass` gives each `LoweredEffect::resources` entry: one per entry when the effect has at most
   `kMaxResources`, else only the entries the pass's shaders reach by name, with two shared words (a black texture, any
   sampler) for the rest. Handles are fixed for a recording; the values change every frame, so they stay in the region.
   - `static float4 Timer = OrgFxValues.Load<float4>(OrgFxValuesOffset + 16u);` at the variable's offset. Bools compare
     with zero. Arrays, matrices and structs load element by element into initializer lists (DXC's SPIR-V ignores
     `row_major` in templated loads, so matrices are built from scalars with FXC's register layout).
   - `static Texture2D TextureColor = ResourceDescriptorHeap[OrgFxHandle(3)];`, samplers from `SamplerDescriptorHeap`.
3. **Entry wrappers.** The vertex wrapper takes `SV_VertexID` and builds the user's input (struct members by semantic:
   `POSITION`/`SV_Position` from the quad corner, `TEXCOORD0` from its UV, anything else zero with a warning) for a
   six-vertex quad with the corners and UVs of FX11 hosts' four-vertex strip, then calls the user's entry with the pass's
   uniform arguments. Outputs and inputs are flattened with `[[vk::location(n)]]`: locations go to the vertex outputs in
   order (arrays take one per element), and each pixel input takes the location of the output whose semantic name and
   index range covers it, because Vulkan links stages by location where FX matched them by semantic. A pixel input no
   output writes reads zero, with a warning. A vertex `POSITION` output is the position, and a pixel `POSITION` input the
   fragment's, unless the vertex entry writes `SV_Position` too: then `POSITION` is an ordinary output. `COLORn` outputs become
   `SV_Targetn`.
   Structs in structs are flattened with FXC's semantics: the members' own, or, when a struct (the parameter, return value or
   member) carries a semantic, that name with an index that counts up over all its members, one per array element or matrix
   register, whatever semantics they have themselves. The outermost struct with a semantic wins. An array of structs needs
   one, since its elements would repeat the members' semantics. An interpolation modifier on a struct holds for the members
   without one.
4. **DXC flags**: `-HV 2018` (FXC-era rules: `&&`, `||` and `?:` on vectors are allowed and evaluate both sides), warnings
   logged and not fatal, `vs_6_6`/`ps_6_6`.

### Arrays indexed by a uniform

FX11 reads the uniform each time it applies the pass. A lowered pass is one element's source, so the host does the choosing:
`IndexVariables` names the uniforms, and `SelectPass`, `LayoutPass` and `LowerPass` take their values (`IndexValues`). An index
past the end takes element 0, as in FX11. When a value changes the host lowers and builds the pass again.

## DXC rewrites (`RewriteForDxc`)

Some preset code compiles with FXC and not with DXC, or compiles with both and gives other values. `RewriteForDxc` parses the preprocessed text with tree-sitter's HLSL
grammar and rewrites what it fully understands, on the same lines, before the parse:

1. A class or struct declared inside a function whose static methods read the function's parameters or earlier locals (NAT's
   `MultiLUT_T`: `func_t::run` reads `dni`). DXC: "reference to local variable declared in enclosing function". The values
   a method reads become extra parameters, and every `Class::method(...)` call in the function passes them.
2. A local brace initializer of a struct that holds a texture or sampler (NAT's `Texture2DAtlas r = {t, k};`). DXC:
   "initializer for type unimplemented". It becomes a declaration and one assignment per member.
3. A local or an `out` parameter without a value (`float3 sum; for (...) sum += ...;`). FXC starts it at zero and says
   nothing. DXC leaves it undefined and says nothing either, so the sum holds whatever the register had, NaN included.
   Numeric scalars, vectors, matrices, arrays and structs of these get ` = (T)0`, each declarator of a statement and those of
   `for` loops too, and an `out` parameter is set at the start of the function, so an early return leaves it at zero.
   `static`, `const`, `uniform` and `groupshared` declarations, globals, textures, samplers and structs that hold one are left
   alone. So is a local with the name of its own type, which hides the type from the cast (Info note).

The text is preprocessed, so what a macro declares is an ordinary declaration here. A zero that is overwritten before it is
read is gone after optimisation, with two exceptions: an array indexed by a variable is really filled, and a struct the entry
point returns has its outputs stored twice.

Anything else is left as it is with an Info note, and DXC's error then names it. Assignment to a vector constructor
(`float2(a, b) = ...;`, NAT's `enbeffectprepass.fx`) is not rewritten.

## Offline check (`tests/Fx/FxParseCheck.cpp`)

`ORGFxParseCheck` (built with `ORG_MODULE_SERVICES_BUILD_TESTS`, Windows only) runs a host's text steps on each `.fx`
(`D3DPreprocess` with includes from the preset folder, stringify expansion, `#line` stripping), parses it and prints the
techniques, chains, passes, entry resolution, globals with their offsets and defaults, textures, samplers, UI variables
and every diagnostic. It compiles pixel entries with FXC (`ps_5_0`) until one reads `$Globals` and compares each
variable's offset, size and default bytes with FXC's reflection. With `--dxc <dxc.exe>` it also lowers every pass and
compiles both wrappers with DXC to SPIR-V and to DXIL, keeping the sources and listings in `--out`. A listing that
computes with an undefined value fails the stage. `--no-rewrite` leaves the DXC rewrites out, to show what they change.
The tests run it over `tests/Fx/testdata`: `constructs.fx` (the syntax presets do not use), `shader-arrays.fx`,
`packing.fx`, `many-resources.fx` and `dxc-rewrites.fx` (the rewrites and the cases left alone). `ORGFxRewriteTests`
checks the text of the third rewrite case by case, `ORGFxValuesTests` checks `Values` against FX11's accessor rules, and
`ORGFxLowerTests` the array indices FX11 takes and refuses and the semantics of nested structs. `--fx5` also compiles a
file with FXC's `fx_5_0`, to show that FX11 accepts it.

```
ORGFxParseCheck [-v] [--fx5] [--dxc C:\VulkanSDK\<ver>\Bin\dxc.exe] [--no-rewrite] [--out <folder>] [--expect-rewrites <n>] <preset folder or .fx>...
```

Over the presets it was developed against (NAT 3.1.1C, Rudy ENB for Obsidian Weathers; Silent Horizons is encrypted and
not readable), every file parses with no errors, `$Globals` layout and default values match FXC's reflection, and every
pass of the effects those presets run lowers and compiles with DXC.

## Not supported

- Encrypted (`KIEFX`) presets. An encrypted file never gives out its source, only the effect compiled to D3D11 bytecode
  (DXBC). Running it would take a translation from that bytecode to SPIR-V, and this library translates from source only.
- Geometry, hull, domain and compute shaders, stream output, UAVs, `shared` variables and effect pools, `interface`, MSAA
  textures: parsed and reported.
- Arrays of textures and samplers, and `string` arguments: reported by the lowering or by DXC.
- DX9-style render states (`ZEnable`, `AlphaBlendEnable`) and `sampler_state` initializers: parsed and reported.
- A pass that reaches more than `kMaxReachedResources` textures and samplers.
