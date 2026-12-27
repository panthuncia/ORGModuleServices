#include <ORGModuleServices/Fx/FxRewrite.h>

#include <tree_sitter/api.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

extern "C" const TSLanguage* tree_sitter_hlsl();

namespace org::services::fx {
namespace {
/** @brief Replaces [begin, end) with text; an insertion has begin == end. */
struct Edit {
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    std::string text;
};

struct LocalValue {
    std::string name;
    std::string declaration;  // the parameter it becomes: its type and declarator, as "float3 color" or "float w[4]"
    std::uint32_t begin = 0;  // where it is declared
    std::uint32_t scopeEnd = ~0u;  // where its scope ends; a parameter's holds the whole function

    bool VisibleAt(std::uint32_t a_at) const { return begin < a_at && a_at < scopeEnd; }
};

struct Member {
    std::string name;
    std::string type;
    bool array = false;
};

struct StructInfo {
    std::vector<Member> members;
    std::vector<std::string> bases;
    bool ok = true;          // every member understood
    bool ambiguous = false;  // more than one struct by this name
    bool holdsObject = false;
};

bool IsObjectType(std::string_view a_type) {
    static constexpr std::string_view kPrefixes[] = { "Texture", "RWTexture", "Buffer", "RWBuffer", "StructuredBuffer", "RWStructuredBuffer",
        "AppendStructuredBuffer", "ConsumeStructuredBuffer", "ByteAddressBuffer", "RWByteAddressBuffer", "SamplerState",
        "SamplerComparisonState", "sampler" };
    return std::ranges::any_of(kPrefixes, [&](std::string_view p) { return a_type.starts_with(p); });
}

/** @brief A scalar, vector or matrix type, as FXC and DXC both name them: float, uint3, min16float4x4. */
bool IsNumericName(std::string_view a_type) {
    static constexpr std::string_view kScalars[] = { "min16float", "min10float", "min16int", "min12int", "min16uint", "float16_t", "float32_t", "float64_t",
        "int16_t", "int32_t", "int64_t", "uint16_t", "uint32_t", "uint64_t", "float", "half", "double", "int", "uint", "dword", "bool", "vector", "matrix" };
    const auto digit = [](char c) { return c >= '1' && c <= '4'; };
    return std::ranges::any_of(kScalars, [&](std::string_view scalar) {
        if (!a_type.starts_with(scalar)) {
            return false;
        }
        const auto rest = a_type.substr(scalar.size());
        return rest.empty() || (rest.size() == 1 && digit(rest[0])) || (rest.size() == 3 && digit(rest[0]) && rest[1] == 'x' && digit(rest[2]));
    });
}

bool IsIdentifier(char a_char) { return std::isalnum(static_cast<unsigned char>(a_char)) || a_char == '_'; }

class Rewriter {
public:
    explicit Rewriter(std::string_view a_text) :
        text(a_text) {}

    DxcRewrite Run() {
        DxcRewrite out;
        out.text = std::string(text);
        std::unique_ptr<TSParser, decltype(&ts_parser_delete)> parser(ts_parser_new(), &ts_parser_delete);
        if (!ts_parser_set_language(parser.get(), tree_sitter_hlsl())) {
            out.diagnostics.push_back({ Severity::Info, 0, "the HLSL grammar does not match the tree-sitter runtime; nothing rewritten" });
            return out;
        }
        std::unique_ptr<TSTree, decltype(&ts_tree_delete)> tree(
            ts_parser_parse_string(parser.get(), nullptr, text.data(), static_cast<std::uint32_t>(text.size())), &ts_tree_delete);
        if (!tree) {
            out.diagnostics.push_back({ Severity::Info, 0, "the text could not be parsed; nothing rewritten" });
            return out;
        }
        diagnostics = &out.diagnostics;
        const TSNode root = ts_tree_root_node(tree.get());
        CollectStructs(root);
        CollectFunctionBodies();
        Walk(root, [&](TSNode a_node) {
            if (Type(a_node) == "function_definition") {
                if (ts_node_has_error(a_node)) {
                    if (const auto body = Field(a_node, "body"); !ts_node_is_null(body) && NeedsLook(body)) {
                        Note(a_node, std::format("'{}' did not parse cleanly; its code is left as it is", FunctionName(a_node)));
                    }
                } else {
                    RewriteCaptures(a_node, out.capturesRewritten);
                    RewriteInitializers(a_node, out.initializersRewritten);
                }
                return false;  // a local class's methods are handled with their enclosing function
            }
            return true;
        });
        ZeroUnsetValues(root, out.valuesZeroed);
        out.text = Apply();
        return out;
    }

private:
    std::string_view text;
    std::vector<Diagnostic>* diagnostics = nullptr;
    std::vector<Edit> edits;
    std::unordered_map<std::string, StructInfo> structs;
    std::unordered_map<std::string, std::string> typedefs;                 // a name and the type it stands for; empty when it is an array's
    std::vector<std::pair<std::uint32_t, std::uint32_t>> functionBodies;  // outermost ones, from '{' to '}'

    // Nodes.

    std::string_view Text(TSNode a_node) const { return text.substr(ts_node_start_byte(a_node), ts_node_end_byte(a_node) - ts_node_start_byte(a_node)); }
    static std::string_view Type(TSNode a_node) { return ts_node_type(a_node); }
    static std::uint32_t Line(TSNode a_node) { return ts_node_start_point(a_node).row + 1; }
    static TSNode Field(TSNode a_node, const char* a_field) { return ts_node_child_by_field_name(a_node, a_field, static_cast<std::uint32_t>(std::strlen(a_field))); }

    static std::vector<TSNode> Fields(TSNode a_node, const char* a_field) {
        std::vector<TSNode> found;
        const auto count = ts_node_child_count(a_node);
        for (std::uint32_t i = 0; i < count; ++i) {
            if (const char* name = ts_node_field_name_for_child(a_node, i); name && std::strcmp(name, a_field) == 0) {
                found.push_back(ts_node_child(a_node, i));
            }
        }
        return found;
    }

    /** @brief Pre-order; a_visit returns whether to descend. */
    template <class Visit>
    static void Walk(TSNode a_node, Visit&& a_visit) {
        if (!a_visit(a_node)) {
            return;
        }
        const auto count = ts_node_child_count(a_node);
        for (std::uint32_t i = 0; i < count; ++i) {
            Walk(ts_node_child(a_node, i), a_visit);
        }
    }

    bool HasChild(TSNode a_node, std::string_view a_type, std::string_view a_text) const {
        const auto count = ts_node_child_count(a_node);
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto child = ts_node_child(a_node, i);
            if (Type(child) == a_type && Text(child) == a_text) {
                return true;
            }
        }
        return false;
    }

    /** @brief The identifier a declarator declares, through array and init declarators; null when there is none. */
    static TSNode DeclaredName(TSNode a_declarator) {
        for (TSNode d = a_declarator; !ts_node_is_null(d);) {
            const auto type = Type(d);
            if (type == "identifier" || type == "field_identifier") {
                return d;
            }
            d = Field(d, "declarator");
        }
        return {};
    }

    static TSNode FunctionDeclarator(TSNode a_definition) {
        for (TSNode d = Field(a_definition, "declarator"); !ts_node_is_null(d); d = Field(d, "declarator")) {
            if (Type(d) == "function_declarator") {
                return d;
            }
        }
        return {};
    }

    std::string FunctionName(TSNode a_definition) const {
        const auto declarator = FunctionDeclarator(a_definition);
        const auto name = ts_node_is_null(declarator) ? TSNode{} : Field(declarator, "declarator");
        return ts_node_is_null(name) ? std::string("?") : std::string(Text(name));
    }

    /**
			* @brief Whether a body holds a construct a rewrite would look at, so an unparsed one is worth a note. FX technique blocks
			* also parse as broken function definitions, and hold none of these.
			*/
    bool NeedsLook(TSNode a_body) const {
        const auto body = Text(a_body);
        return body.find("class ") != std::string_view::npos || body.find("struct ") != std::string_view::npos || body.find("= {") != std::string_view::npos ||
               body.find("={") != std::string_view::npos;
    }

    void Note(TSNode a_node, std::string a_message) { diagnostics->push_back({ Severity::Info, Line(a_node), std::move(a_message) }); }

    // The values a scope declares: parameters and locals, with the text each becomes as a parameter.

    /** @brief The end of the block a local declaration is in. A for's variable counts as visible after its loop, as old HLSL has it. */
    static std::uint32_t ScopeEnd(TSNode a_declaration) {
        for (TSNode n = ts_node_parent(a_declaration); !ts_node_is_null(n); n = ts_node_parent(n)) {
            if (Type(n) == "compound_statement") {
                return ts_node_end_byte(n);
            }
        }
        return ~0u;
    }

    void AddValue(std::vector<LocalValue>& a_values, TSNode a_type, TSNode a_declarator, std::uint32_t a_scopeEnd = ~0u) const {
        TSNode declarator = a_declarator;
        if (Type(declarator) == "init_declarator") {
            declarator = Field(declarator, "declarator");
        }
        const auto name = DeclaredName(declarator);
        if (ts_node_is_null(name) || ts_node_is_null(a_type)) {
            return;
        }
        a_values.push_back({ std::string(Text(name)), std::format("{} {}", Text(a_type), Text(declarator)), ts_node_start_byte(name), a_scopeEnd });
    }

    void AddParameters(std::vector<LocalValue>& a_values, TSNode a_definition) const {
        const auto declarator = FunctionDeclarator(a_definition);
        const auto parameters = ts_node_is_null(declarator) ? TSNode{} : Field(declarator, "parameters");
        if (ts_node_is_null(parameters)) {
            return;
        }
        const auto count = ts_node_named_child_count(parameters);
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto parameter = ts_node_named_child(parameters, i);
            if (Type(parameter) == "parameter_declaration") {
                AddValue(a_values, Field(parameter, "type"), Field(parameter, "declarator"));
            }
        }
    }

    /** @brief The locals declared in a_body, not counting those of local classes. */
    void AddLocals(std::vector<LocalValue>& a_values, TSNode a_body) const {
        Walk(a_body, [&](TSNode a_node) {
            const auto type = Type(a_node);
            if (type == "class_specifier" || type == "struct_specifier" || type == "function_definition") {
                return false;
            }
            if (type == "declaration") {
                const auto declaredType = Field(a_node, "type");
                for (const auto& declarator : Fields(a_node, "declarator")) {
                    AddValue(a_values, declaredType, declarator, ScopeEnd(a_node));
                }
            }
            return true;
        });
    }

    // Rewrite 1: a local class's static methods that read the enclosing function's values.

    void RewriteCaptures(TSNode a_function, std::uint32_t& a_count) {
        const auto body = Field(a_function, "body");
        if (ts_node_is_null(body)) {
            return;
        }
        std::vector<TSNode> classes;
        Walk(body, [&](TSNode a_node) {
            const auto type = Type(a_node);
            if ((type == "class_specifier" || type == "struct_specifier") && !ts_node_is_null(Field(a_node, "body"))) {
                classes.push_back(a_node);
                return false;
            }
            return type != "function_definition";
        });
        if (classes.empty()) {
            return;
        }

        std::vector<LocalValue> enclosing;
        AddParameters(enclosing, a_function);
        AddLocals(enclosing, body);
        const auto functionName = FunctionName(a_function);
        for (const auto& cls : classes) {
            const auto className = std::string(Text(Field(cls, "name")));
            const auto members = Field(cls, "body");
            std::map<std::string, std::vector<TSNode>> methods;
            const auto count = ts_node_named_child_count(members);
            for (std::uint32_t i = 0; i < count; ++i) {
                if (const auto member = ts_node_named_child(members, i); Type(member) == "function_definition") {
                    methods[FunctionName(member)].push_back(member);
                }
            }
            for (const auto& [name, overloads] : methods) {
                RewriteMethod(a_function, functionName, cls, className, name, overloads, enclosing, a_count);
            }
        }
    }

    void RewriteMethod(TSNode a_function, const std::string& a_functionName, TSNode a_class, const std::string& a_className, const std::string& a_name,
        const std::vector<TSNode>& a_overloads, const std::vector<LocalValue>& a_enclosing, std::uint32_t& a_count) {
        const TSNode method = a_overloads.front();
        const auto methodBody = Field(method, "body");
        if (ts_node_is_null(methodBody)) {
            return;
        }

        // What the method declares itself, and the enclosing values it reads.
        std::vector<LocalValue> own;
        AddParameters(own, method);
        AddLocals(own, methodBody);
        std::set<std::string> ownNames;
        for (const auto& v : own) {
            ownNames.insert(v.name);
        }
        const auto classBegin = ts_node_start_byte(a_class);
        std::set<std::string> read;
        std::string written;
        Walk(methodBody, [&](TSNode a_node) {
            if (Type(a_node) != "identifier") {
                return true;
            }
            const auto parent = ts_node_parent(a_node);
            if (Type(parent) == "qualified_identifier") {
                return false;
            }
            const std::string name(Text(a_node));
            if (ownNames.contains(name)) {
                return false;
            }
            if (!std::ranges::any_of(a_enclosing, [&](const LocalValue& v) { return v.name == name && v.VisibleAt(classBegin); })) {
                return false;
            }
            read.insert(name);
            const auto parentType = Type(parent);
            const bool assigned = parentType == "assignment_expression" && ts_node_eq(Field(parent, "left"), a_node);
            if (assigned || parentType == "update_expression") {
                written = name;
            }
            return false;
        });
        if (read.empty()) {
            return;
        }

        const auto where = std::format("'{}::{}' in '{}'", a_className, a_name, a_functionName);
        if (a_overloads.size() > 1) {
            return Note(method, std::format("{} reads the function's values but has overloads; left as it is", where));
        }
        if (!HasChild(method, "storage_class_specifier", "static")) {
            return Note(method, std::format("{} reads the function's values but is not static; left as it is", where));
        }
        if (!written.empty()) {
            return Note(method, std::format("{} writes the function's '{}'; left as it is", where, written));
        }

        // The calls: Class::method(...) in the function, and none the rewrite cannot see.
        std::vector<TSNode> calls;
        bool unseen = false;
        Walk(Field(a_function, "body"), [&](TSNode a_node) {
            if (Type(a_node) != "call_expression") {
                return true;
            }
            const auto callee = Field(a_node, "function");
            const bool insideClass = ts_node_start_byte(a_node) >= classBegin && ts_node_end_byte(a_node) <= ts_node_end_byte(a_class);
            if (Type(callee) == "qualified_identifier" && Text(Field(callee, "scope")) == a_className && Text(Field(callee, "name")) == a_name) {
                if (insideClass) {
                    unseen = true;
                } else {
                    calls.push_back(a_node);
                }
            } else if ((Type(callee) == "identifier" && insideClass && Text(callee) == a_name) ||
                       (Type(callee) == "field_expression" && Text(Field(callee, "field")) == a_name)) {
                unseen = true;
            }
            return true;
        });
        if (unseen) {
            return Note(method, std::format("{} is called from inside its class or through an instance; left as it is", where));
        }

        // The values as parameters, in the order the function declares them. Of several visible by one name, the last declared
        // hides the others.
        std::vector<const LocalValue*> captured;
        for (const auto& v : a_enclosing) {
            if (!read.contains(v.name) || !v.VisibleAt(classBegin)) {
                continue;
            }
            if (const auto same = std::ranges::find(captured, v.name, &LocalValue::name); same != captured.end()) {
                *same = &v;
            } else {
                captured.push_back(&v);
            }
        }
        std::string parameters, arguments;
        for (const auto* v : captured) {
            parameters += ", " + v->declaration;
            arguments += ", " + v->name;
        }
        const auto parameterList = Field(FunctionDeclarator(method), "parameters");
        const bool noParameters = ts_node_named_child_count(parameterList) == 0;
        if (!noParameters && ts_node_named_child_count(parameterList) == 1 && Text(ts_node_named_child(parameterList, 0)) == "void") {
            return Note(method, std::format("{} takes (void); left as it is", where));
        }
        edits.push_back({ ts_node_end_byte(parameterList) - 1, ts_node_end_byte(parameterList) - 1, noParameters ? parameters.substr(2) : parameters });
        for (const auto& call : calls) {
            const auto args = Field(call, "arguments");
            const auto at = ts_node_end_byte(args) - 1;
            edits.push_back({ at, at, ts_node_named_child_count(args) == 0 ? arguments.substr(2) : arguments });
        }
        Note(method, std::format("{} reads {} of the function; they are passed as parameters ({} calls)", where, arguments.substr(2), calls.size()));
        ++a_count;
    }

    // Rewrite 2: brace initializers of structs that hold a texture or sampler.

    void CollectStructs(TSNode a_root) {
        Walk(a_root, [&](TSNode a_node) {
            const auto type = Type(a_node);
            if (type != "struct_specifier" && type != "class_specifier") {
                return true;
            }
            const auto name = Field(a_node, "name");
            const auto body = Field(a_node, "body");
            if (ts_node_is_null(name) || ts_node_is_null(body)) {
                return true;
            }
            StructInfo info;
            info.ok = !ts_node_has_error(a_node);
            for (std::uint32_t i = 0; i < ts_node_named_child_count(a_node); ++i) {
                if (const auto clause = ts_node_named_child(a_node, i); Type(clause) == "base_class_clause") {
                    for (std::uint32_t b = 0; b < ts_node_named_child_count(clause); ++b) {
                        info.bases.emplace_back(Text(ts_node_named_child(clause, b)));
                    }
                }
            }
            const auto count = ts_node_named_child_count(body);
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto field = ts_node_named_child(body, i);
                if (Type(field) != "field_declaration" || HasChild(field, "storage_class_specifier", "static")) {
                    continue;
                }
                const auto fieldType = Field(field, "type");
                for (const auto& declarator : Fields(field, "declarator")) {
                    const auto declared = DeclaredName(declarator);
                    if (ts_node_is_null(declared) || ts_node_is_null(fieldType)) {
                        info.ok = false;
                        continue;
                    }
                    info.members.push_back({ std::string(Text(declared)), std::string(Text(fieldType)), Type(declarator) != Type(declared) });
                }
            }
            auto [it, added] = structs.try_emplace(std::string(Text(name)), info);
            if (!added) {
                // What any of them holds counts for all: which one a name means depends on the scope.
                auto& known = it->second;
                known.ambiguous = true;
                known.ok &= info.ok;
                known.members.insert(known.members.end(), info.members.begin(), info.members.end());
                known.bases.insert(known.bases.end(), info.bases.begin(), info.bases.end());
            }
            return true;
        });
        // Holding an object, through members that are structs that do.
        for (bool changed = true; changed;) {
            changed = false;
            for (auto& [name, info] : structs) {
                const auto holds = [&](const std::string& a_type) {
                    if (IsObjectType(a_type)) {
                        return true;
                    }
                    const auto found = structs.find(a_type);
                    return found != structs.end() && found->second.holdsObject;
                };
                if (!info.holdsObject && (std::ranges::any_of(info.members, [&](const Member& m) { return holds(m.type); }) || std::ranges::any_of(info.bases, holds))) {
                    info.holdsObject = true;
                    changed = true;
                }
            }
        }
    }

    void RewriteInitializers(TSNode a_function, std::uint32_t& a_count) {
        const auto body = Field(a_function, "body");
        if (ts_node_is_null(body)) {
            return;
        }
        Walk(body, [&](TSNode a_node) {
            if (Type(a_node) != "declaration") {
                return true;
            }
            const auto typeNode = Field(a_node, "type");
            const auto found = ts_node_is_null(typeNode) ? structs.end() : structs.find(std::string(Text(typeNode)));
            if (found == structs.end() || !found->second.holdsObject) {
                return false;
            }
            const auto declarators = Fields(a_node, "declarator");
            const bool braced = std::ranges::any_of(declarators, [&](TSNode d) {
                return Type(d) == "init_declarator" && Type(Field(d, "value")) == "initializer_list";
            });
            if (!braced) {
                return false;
            }
            const auto& info = found->second;
            const auto where = std::format("the '{}' initializer", found->first);
            if (info.ambiguous || !info.ok) {
                return Note(a_node, std::format("{}: the struct has more than one definition or a member the rewrite does not read; left as it is", where)), false;
            }
            if (declarators.size() != 1 || HasChild(a_node, "type_qualifier", "const") || ts_node_named_child_count(a_node) > 2) {
                return Note(a_node, std::format("{} declares more than one value, or a const or static one; left as it is", where)), false;
            }
            const auto values = Field(declarators.front(), "value");
            const auto elements = ts_node_named_child_count(values);
            const bool simple = std::ranges::none_of(info.members, [&](const Member& m) { return m.array || structs.contains(m.type); });
            bool nested = false;
            for (std::uint32_t i = 0; i < elements; ++i) {
                nested |= Type(ts_node_named_child(values, i)) == "initializer_list";
            }
            if (!simple || nested || elements != info.members.size()) {
                return Note(a_node, std::format("{} has {} values for {} members, or nested braces, arrays or struct members; left as it is", where, elements, info.members.size())), false;
            }

            const auto declarator = Field(declarators.front(), "declarator");
            const auto name = std::string(Text(DeclaredName(declarator)));
            std::string replacement = std::format("{} {};", Text(typeNode), Text(declarator));
            for (std::uint32_t i = 0; i < elements; ++i) {
                replacement += std::format(" {}.{} = ({});", name, info.members[i].name, Text(ts_node_named_child(values, i)));
            }
            edits.push_back({ ts_node_start_byte(a_node), ts_node_end_byte(a_node), std::move(replacement) });
            Note(a_node, std::format("{} for '{}' is assigned member by member", where, name));
            ++a_count;
            return false;
        });
    }

    // Rewrite 3: locals and out parameters that start without a value.

    /**
     * @brief The outermost function bodies, found by their braces: a '{' after a parameter list, or after its semantic. The tree
     * alone does not tell, since technique blocks and state objects are no HLSL and can leave the globals after them in a
     * broken function.
     */
    void CollectFunctionBodies() {
        std::uint32_t begin = 0, depth = 0;  // of the body the scan is in; depth 0 outside one
        std::uint32_t last = 0;              // one past the last character that is no space or comment
        const auto size = static_cast<std::uint32_t>(text.size());
        for (std::uint32_t i = 0; i < size; ++i) {
            const char c = text[i];
            if (std::isspace(static_cast<unsigned char>(c))) {
                continue;
            }
            if (c == '/' && i + 1 < size && (text[i + 1] == '/' || text[i + 1] == '*')) {
                const bool line = text[i + 1] == '/';
                const auto end = line ? text.find('\n', i) : text.find("*/", i + 2);
                if (end == std::string_view::npos) {
                    return;
                }
                i = static_cast<std::uint32_t>(end) + (line ? 0 : 1);
                continue;
            }
            if (c == '"') {
                for (++i; i < size && text[i] != '"'; ++i) {
                    i += text[i] == '\\' ? 1 : 0;
                }
            } else if (c == '{') {
                if (depth) {
                    ++depth;
                } else if (EndsParameterList(last)) {
                    begin = i;
                    depth = 1;
                }
            } else if (c == '}' && depth && --depth == 0) {
                functionBodies.emplace_back(begin, i);
            }
            last = i + 1;
        }
    }

    bool EndsParameterList(std::uint32_t a_end) const {
        const auto skip = [&](auto&& a_is) {
            while (a_end && a_is(text[a_end - 1])) {
                --a_end;
            }
        };
        const auto space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
        if (a_end && IsIdentifier(text[a_end - 1])) {
            skip(IsIdentifier);
            skip(space);
            if (!a_end || text[a_end - 1] != ':') {
                return false;
            }
            --a_end;
            skip(space);
        }
        if (!a_end || text[a_end - 1] != ')') {
            return false;
        }
        // A cbuffer's or a sampler's ": register(b0)" is no parameter list.
        std::uint32_t open = 0;
        do {
            --a_end;
            open += text[a_end] == ')' ? 1 : text[a_end] == '(' ? -1 : 0;
        } while (a_end && open);
        skip(space);
        const auto end = a_end;
        skip(IsIdentifier);
        return text.substr(a_end, end - a_end) != "register";
    }

    bool InFunctionBody(std::uint32_t a_at) const {
        return std::ranges::any_of(functionBodies, [&](const auto& b) { return a_at > b.first && a_at < b.second; });
    }

    enum class Zero { Yes, Object, Unknown };

    /** @brief Whether (a_type)0 makes a value of the type. Object: it is or holds a texture or sampler, which has no zero. */
    Zero CanZero(std::string a_type, std::uint32_t a_depth = 0) const {
        if (const auto at = a_type.find('<'); at != std::string::npos && !IsObjectType(a_type)) {
            a_type.resize(at);
        }
        while (!a_type.empty() && std::isspace(static_cast<unsigned char>(a_type.back()))) {
            a_type.pop_back();
        }
        if (a_type.starts_with("unsigned ") || IsNumericName(a_type)) {
            return Zero::Yes;
        }
        if (IsObjectType(a_type)) {
            return Zero::Object;
        }
        if (a_depth > 16) {
            return Zero::Unknown;
        }
        if (const auto alias = typedefs.find(a_type); alias != typedefs.end()) {
            return alias->second.empty() ? Zero::Unknown : CanZero(alias->second, a_depth + 1);
        }
        const auto found = structs.find(a_type);
        if (found == structs.end()) {
            return Zero::Unknown;
        }
        const auto& info = found->second;
        if (info.holdsObject) {
            return Zero::Object;
        }
        if (!info.ok || (info.members.empty() && info.bases.empty())) {
            return Zero::Unknown;
        }
        auto result = Zero::Yes;
        const auto take = [&](const std::string& a_part) {
            const auto part = CanZero(a_part, a_depth + 1);
            result = part == Zero::Object || result == Zero::Object ? Zero::Object : part == Zero::Yes ? result : part;
        };
        for (const auto& member : info.members) {
            take(member.type);
        }
        std::ranges::for_each(info.bases, take);
        return result;
    }

    /** @brief The name of a declaration's type, without a struct's body; empty when it has none. */
    std::string TypeName(TSNode a_type) const {
        if (ts_node_is_null(a_type)) {
            return {};
        }
        if (const auto type = Type(a_type); type == "struct_specifier" || type == "class_specifier") {
            const auto name = Field(a_type, "name");
            return ts_node_is_null(name) ? std::string{} : std::string(Text(name));
        }
        return std::string(Text(a_type));
    }

    /** @brief The dimensions after a declarator's name, "[4][2]" or nothing; no value when it is no plain variable of known size. */
    std::optional<std::string> Dimensions(TSNode a_declarator) const {
        for (TSNode d = a_declarator; Type(d) != "identifier"; d = Field(d, "declarator")) {
            if (Type(d) != "array_declarator" || ts_node_is_null(Field(d, "size"))) {
                return std::nullopt;
            }
        }
        return std::string(text.substr(ts_node_end_byte(DeclaredName(a_declarator)), ts_node_end_byte(a_declarator) - ts_node_end_byte(DeclaredName(a_declarator))));
    }

    /** @brief Whether a word before a declaration's type is one of a_words. */
    bool HasModifier(TSNode a_declaration, TSNode a_type, std::initializer_list<std::string_view> a_words) const {
        for (std::uint32_t i = 0; i < ts_node_child_count(a_declaration); ++i) {
            const auto child = ts_node_child(a_declaration, i);
            if (ts_node_start_byte(child) >= ts_node_start_byte(a_type)) {
                break;
            }
            if (std::ranges::find(a_words, Text(child)) != a_words.end()) {
                return true;
            }
        }
        return false;
    }

    /** @brief Whether the function around a_at declares a value named like the type before a_end: the type can't be written there. */
    bool Hidden(const std::string& a_type, std::uint32_t a_at, std::uint32_t a_end, const std::vector<LocalValue>& a_values) const {
        const auto body = std::ranges::find_if(functionBodies, [&](const auto& b) { return a_at >= b.first && a_at < b.second; });
        const auto begin = body == functionBodies.begin() || body == functionBodies.end() ? 0u : std::prev(body)->second;
        return std::ranges::any_of(a_values, [&](const LocalValue& v) { return v.name == a_type && v.begin >= begin && v.begin < a_end; });
    }

    /**
     * @brief FXC starts a value it may read before a write at zero, as in a sum without a start. DXC leaves it undefined, so the
     * GPU reads what its register held. A value that is written first costs nothing: the compiler drops the zero.
     */
    void ZeroUnsetValues(TSNode a_root, std::uint32_t& a_count) {
        std::vector<LocalValue> named;  // every parameter and local, for Hidden
        Walk(a_root, [&](TSNode a_node) {
            const auto type = Type(a_node);
            if (type == "type_definition") {
                for (const auto& declarator : Fields(a_node, "declarator")) {
                    if (Type(declarator) == "type_identifier") {
                        typedefs[std::string(Text(declarator))] = TypeName(Field(a_node, "type"));
                    } else if (Type(declarator) == "array_declarator" && !ts_node_is_null(Field(declarator, "declarator"))) {
                        typedefs[std::string(Text(Field(declarator, "declarator")))] = {};
                    }
                }
            } else if (type == "parameter_declaration") {
                AddValue(named, Field(a_node, "type"), Field(a_node, "declarator"));
            } else if (type == "declaration" && InFunctionBody(ts_node_start_byte(a_node))) {
                for (const auto& declarator : Fields(a_node, "declarator")) {
                    AddValue(named, Field(a_node, "type"), declarator);
                }
            }
            return true;
        });

        const auto count = a_count;
        std::set<std::uint32_t> seen;  // the names looked at, for the check of what the grammar did not read
        Walk(a_root, [&](TSNode a_node) {
            const auto type = Type(a_node);
            if (type == "function_definition") {
                ZeroOutParameters(a_node, named, a_count);
            } else if (type == "declaration" && InFunctionBody(ts_node_start_byte(a_node))) {
                ZeroLocals(a_node, named, seen, a_count);
            }
            return true;
        });
        if (a_count != count) {
            diagnostics->push_back({ Severity::Info, 0, std::format("{} locals and out parameters without a value start at zero, as FXC makes them", a_count - count) });
        }
        NoteUnread(a_root, seen);
    }

    void ZeroLocals(TSNode a_declaration, const std::vector<LocalValue>& a_named, std::set<std::uint32_t>& a_seen, std::uint32_t& a_count) {
        const auto typeNode = Field(a_declaration, "type");
        if (ts_node_is_null(typeNode)) {
            return;
        }
        const auto declarators = Fields(a_declaration, "declarator");
        if (std::ranges::any_of(declarators, [](TSNode d) { return Type(d) == "semantics"; })) {
            return;
        }
        for (const auto& declarator : declarators) {
            if (const auto name = DeclaredName(declarator); !ts_node_is_null(name)) {
                a_seen.insert(ts_node_start_byte(name));
            }
        }
        if (HasModifier(a_declaration, typeNode, { "static", "const", "extern", "uniform", "groupshared", "shared", "volatile" })) {
            return;
        }
        const auto typeName = TypeName(typeNode);
        for (const auto& declarator : declarators) {
            const auto kind = Type(declarator);
            if (kind != "identifier" && kind != "array_declarator") {
                continue;  // it has a value, or is a function's declaration
            }
            const auto name = Text(DeclaredName(declarator));
            const auto end = ts_node_end_byte(declarator);
            const auto dimensions = Dimensions(declarator);
            const auto zero = CanZero(typeName);
            if (zero == Zero::Object) {
                continue;
            }
            if (zero == Zero::Unknown || !dimensions || Hidden(typeName, ts_node_start_byte(a_declaration), end, a_named)) {
                Note(a_declaration, std::format("'{}' has no value and its type '{}' can't be written as a zero here; left as it is", name, typeName));
                continue;
            }
            edits.push_back({ end, end, std::format(" = ({}{})0", typeName, *dimensions) });
            ++a_count;
        }
    }

    void ZeroOutParameters(TSNode a_function, const std::vector<LocalValue>& a_named, std::uint32_t& a_count) {
        const auto body = Field(a_function, "body");
        const auto function = FunctionDeclarator(a_function);
        const auto parameters = ts_node_is_null(function) ? TSNode{} : Field(function, "parameters");
        if (ts_node_is_null(body) || ts_node_is_null(parameters) || ts_node_has_error(parameters) || !Text(body).starts_with('{')) {
            return;
        }
        const auto at = ts_node_start_byte(body) + 1;
        for (std::uint32_t i = 0; i < ts_node_named_child_count(parameters); ++i) {
            const auto parameter = ts_node_named_child(parameters, i);
            const auto typeNode = Type(parameter) == "parameter_declaration" ? Field(parameter, "type") : TSNode{};
            if (ts_node_is_null(typeNode) || !HasModifier(parameter, typeNode, { "out" }) || HasModifier(parameter, typeNode, { "in", "inout" })) {
                continue;
            }
            const auto declarator = Field(parameter, "declarator");
            if (ts_node_is_null(declarator)) {
                continue;  // without a name, nothing reads or writes it
            }
            const auto typeName = TypeName(typeNode);
            const auto dimensions = Dimensions(declarator);
            const auto zero = CanZero(typeName);
            if (zero == Zero::Object) {
                continue;
            }
            if (zero == Zero::Unknown || !dimensions || Hidden(typeName, at, at, a_named)) {
                Note(parameter, std::format("the type of the out parameter '{}' can't be written as a zero; left as it is", Text(declarator)));
                continue;
            }
            edits.push_back({ at, at, std::format(" {} = ({}{})0;", Text(DeclaredName(declarator)), typeName, *dimensions) });
            ++a_count;
        }
    }

    /** @brief Names the locals without a value in code the grammar could not read, which the rewrite did not see. */
    void NoteUnread(TSNode a_root, const std::set<std::uint32_t>& a_seen) {
        if (!ts_node_has_error(a_root)) {
            return;
        }
        for (const auto& [begin, end] : functionBodies) {
            for (std::uint32_t at = begin; at < end;) {
                if (!IsIdentifier(text[at]) || IsIdentifier(text[at - 1])) {
                    ++at;
                    continue;
                }
                std::uint32_t next = at;
                const auto skip = [&](auto&& a_is) {
                    while (next < end && a_is(text[next])) {
                        ++next;
                    }
                };
                skip(IsIdentifier);
                const auto word = text.substr(at, next - at);
                skip([](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; });
                const auto name = next;
                skip(IsIdentifier);
                const auto after = next;
                skip([](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; });
                if (IsNumericName(word) && after > name && (text[next] == ';' || text[next] == ',') && !a_seen.contains(name) && !IsParameter(name)) {
                    diagnostics->push_back({ Severity::Info, static_cast<std::uint32_t>(std::count(text.begin(), text.begin() + at, '\n')) + 1,
                        std::format("'{}' has no value, in code the grammar does not read; left as it is", text.substr(name, after - name)) });
                }
                at = std::max(at + static_cast<std::uint32_t>(word.size()), name);
            }
        }
    }

    /** @brief Whether the text at a_at is inside parentheses: a parameter of a local class's method. */
    bool IsParameter(std::uint32_t a_at) const {
        std::int32_t open = 0;
        while (a_at-- > 0 && text[a_at] != ';' && text[a_at] != '{' && text[a_at] != '}') {
            open += text[a_at] == '(' ? 1 : text[a_at] == ')' ? -1 : 0;
        }
        return open > 0;
    }

    /** @brief The edits applied. A replacement keeps the lines it covered; one that holds an insertion is dropped. */
    std::string Apply() {
        std::vector<Edit> kept;
        for (auto& e : edits) {
            if (e.begin != e.end && std::ranges::any_of(edits, [&](const Edit& o) { return &o != &e && o.begin == o.end && o.begin > e.begin && o.begin < e.end; })) {
                diagnostics->push_back({ Severity::Info, 0, "an initializer that holds a rewritten call is left as it is" });
                continue;
            }
            if (e.begin != e.end) {
                const auto covered = std::count(text.begin() + e.begin, text.begin() + e.end, '\n');
                const auto written = std::count(e.text.begin(), e.text.end(), '\n');
                e.text.append(static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, covered - written)), '\n');
            }
            kept.push_back(std::move(e));
        }
        std::ranges::stable_sort(kept, {}, &Edit::begin);
        std::string out;
        out.reserve(text.size() + 256);
        std::uint32_t at = 0;
        for (const auto& e : kept) {
            out.append(text.substr(at, e.begin - at));
            out.append(e.text);
            at = e.end;
        }
        out.append(text.substr(at));
        return out;
    }
};
}

DxcRewrite RewriteForDxc(std::string_view a_text) {
    return Rewriter(a_text).Run();
}
}
