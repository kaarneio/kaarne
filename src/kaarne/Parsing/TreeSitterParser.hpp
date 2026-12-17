// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "kaarne/Error.hpp"
#include "kaarne/Parsing/Languages.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

extern "C" struct TSParser;

namespace kaarne::Parsing
{
    // One syntactic call site found inside a `Symbol`
    // whose kind is in `LanguageSpec::callable_kinds`. `callee_text` is
    // whatever name text `resolve_name_leaf` could extract from the call's
    // callee expression — a bare name, unqualified; Storage's
    // resolve_call_edges (not this parser) is what turns it into a real
    // symbol_id, against the whole repo's symbol table this one file's
    // parse can't see. Empty `callee_text` (a function pointer, an
    // unresolvable expression) means "no edge, silently".
    struct CallSite
    {
        std::string callee_text;
        std::uint32_t start_byte{}; // the call expression's own extent, not the callee's — Storage may want the whole call site later (e.g. call_count dedup context)
        std::uint32_t end_byte{};

        // Populated only when `callee_text` matches
        // this language's LanguageSpec::include_call_names (GDScript's
        // preload()/load()) AND the call has exactly one string-literal
        // argument: that argument's raw text, quotes included — same
        // verbatim convention as Symbol::include_target. nullopt for
        // every ordinary call (the overwhelming majority) and for a
        // preload/load call whose argument shape doesn't match (0 args,
        // 2+ args, a non-literal expression — honestly unresolved, never
        // guessed at).
        std::optional<std::string> include_target;
    };

    // One named node from a parse. Flat vector + `parent_index`, not a nested
    // tree — matches bitloops' flat-artefacts-plus-parent-id pattern
    // rather than embedding children
    // inline, which is more flexible for a future storage/query layer. A
    // namespace/class appears in this list *and* its members appear
    // separately, each pointing back to it — see Parser::parse_symbols.
    struct Symbol
    {
        std::string kind; // ts_node_type(), e.g. "function_definition"
        std::uint32_t start_line{}; // 1-based, matching bitloops' convention
        std::uint32_t end_line{};   // 1-based, inclusive
        std::uint32_t start_byte{}; // 0-based, matches `text`'s extent exactly
        std::uint32_t end_byte{};   // 0-based, exclusive
        std::string text;

        // Empty when this node kind has no name (a comment, an
        // access_specifier, an anonymous namespace/extern "C" block).
        // Extracted via the C++ declarator chain (function_declarator /
        // pointer_declarator / reference_declarator / qualified_identifier)
        // or GDScript's direct `name` field — see collect_symbols in
        // TreeSitterParser.cpp.
        std::string name;

        // `name` prefixed with every *named* ancestor's own qualified_name,
        // joined with "::" (e.g. "kaarne::Mcp::Server::create"). An unnamed
        // ancestor (anonymous namespace, extern "C" block) is transparent —
        // its children inherit its own inherited prefix unchanged, rather
        // than breaking the chain. Equal to `name` for a top-level symbol.
        std::string qualified_name;

        // Index of this symbol's containing namespace/class/struct/
        // linkage_specification in the *same* returned vector, or nullopt
        // for a top-level symbol. Deliberately an index, not a durable id —
        // only valid relative to the vector it came from. Revisit once
        // there's a storage layer that needs identity to survive past one
        // parse call (bitloops uses content-addressed symbol_id for this).
        std::optional<std::size_t> parent_index;

        // Populated only when `kind` is in this language's
        // `callable_kinds` (a function/method with a real `body` field);
        // empty for every other symbol, including a callable_kinds symbol
        // whose body genuinely contains no calls. Never partially filled by
        // a cache hit — see SymbolStore's extraction cache, which skips
        // re-parsing (and thus re-collecting calls) entirely on a hit and
        // trusts the historical `edge` rows already written instead.
        std::vector<CallSite> calls;

        // v1 scope: C++ `preproc_include` only — GDScript's
        // `preload()`/`load()` is a documented, deliberate gap this pass,
        // not a silent one; see LanguageSpec::include_kinds. Populated
        // only when `kind` matches an include_kinds entry: the raw text of
        // the include's target field, delimiters included ("Foo.hpp" with
        // its quotes, <vector> with its angle brackets) — file_include
        // resolution strips the delimiter itself, this field stays
        // verbatim so a caller can tell a quoted include from a system one
        // without re-parsing the text.
        std::optional<std::string> include_target;

        // v1 scope: C++ `base_class_clause` only —
        // GDScript's `extends_statement` is a documented, deliberate gap
        // this pass, not a silent one; see LanguageSpec::inherits_kinds.
        // Populated only for a container symbol (class_specifier/
        // struct_specifier) that has a base_class_clause child: one entry
        // per base named there, text taken verbatim/spelled-as-written
        // (no leaf-unwrap — same reasoning as `include_target`, since
        // Storage's resolve_inherits_edges wants the full qualified
        // spelling, not just a leaf identifier). Empty for every other
        // symbol, including a class/struct with no base at all.
        std::vector<std::string> base_names;

        // v1 scope: Java `import_declaration` only.
        // Populated only on a TOP-LEVEL container symbol (parent_index ==
        // nullopt) — a compilation unit's imports belong to every type it
        // declares, attached by Parser::parse_symbols after the normal
        // collect_symbols walk, not by collect_symbols itself (imports are
        // never nested inside a class the way base_names are scoped to one
        // container). One entry per non-wildcard import, fully qualified
        // text taken verbatim (no leaf-unwrap — same reasoning as
        // `base_names`). A wildcard import (`import com.foo.*;`) is parked,
        // not included here — see LanguageSpec::ImportSpec's own comment.
        // Empty for every other symbol and every non-Java language.
        std::vector<std::string> import_targets;
    };

    // Result of a parse: the flat symbol vector, plus whether tree-sitter's
    // own error recovery kicked in anywhere in the tree (an ERROR or MISSING
    // node). Surfaced explicitly rather than silently ignored — a grammar
    // with known parse bugs (GDScript's grammar) can produce a *syntactically incomplete* symbol list
    // that looks identical to a clean one unless a caller checks this.
    struct ParseResult
    {
        std::vector<Symbol> symbols;
        bool has_error{};
    };

    // One coarse highlight token: a byte span and its
    // CSS class suffix ("kw" | "str" | "com" | "num" | "punct"). The
    // client paints these as the base layer, with the index's sym-def
    // spans on top as the interactive layer.
    struct HighlightToken
    {
        std::uint32_t start_byte{};
        std::uint32_t end_byte{};
        std::string_view cls;
    };

    // RAII wrapper around a tree-sitter TSParser bound to one language.
    // Construction can fail (unsupported language), so this follows the
    // same private-constructor + factory convention as Mcp::Server.
    class Parser
    {
    public:
        static std::expected<Parser, Error> create(const LanguageSpec& spec);

        ~Parser();
        Parser(const Parser&) = delete;
        Parser& operator=(const Parser&) = delete;
        Parser(Parser&& other) noexcept;
        Parser& operator=(Parser&& other) noexcept;

        // Parses `source` and returns every named symbol, recursing into
        // this language's container kinds (namespace/class/struct/
        // linkage_specification for C++, class_definition for GDScript —
        // see LanguageSpec) but not into function bodies: a function is a
        // leaf, its locals aren't symbols.
        [[nodiscard]] std::expected<ParseResult, Error> parse_symbols(std::string_view source) const;

        // The coarse token classifier over the parse
        // tree we already produce. Walks EVERY node (anonymous included):
        // a named node matching the spec's comment/string/number kind
        // lists becomes one whole token (no descent — a string's quote
        // children are part of the string); an anonymous leaf classifies
        // by shape (first char alphabetic/underscore → "kw", else
        // "punct"); everything else descends. Best-effort by design — a
        // null tree answers an empty vector, never an error (highlighting
        // is decoration, not data).
        [[nodiscard]] std::vector<HighlightToken> collect_highlight_tokens(std::string_view source) const;

    private:
        Parser(TSParser* parser, LanguageSpec spec);
        TSParser* parser_ = nullptr;
        LanguageSpec spec_;
    };
} // namespace kaarne::Parsing
