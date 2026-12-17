// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <array>
#include <optional>
#include <span>
#include <string_view>

extern "C" struct TSLanguage;

namespace kaarne::Parsing
{
    // Per-language node-type vocabulary that Parser::collect_symbols needs —
    // node type *names* are per-grammar (e.g. Python's tree-sitter grammar
    // also has "class_definition", different body shape), so this can't be
    // a single hardcoded list shared across languages.
    struct LanguageSpec
    {
        const TSLanguage* language;

        // "cpp" | "gdscript" — the one canonical name every caller should
        // compare against via Languages::find_by_name/all (below) instead
        // of a hardcoded string literal. SymbolStore.cpp's
        // `index_file` and Server.cpp's `parse`/`index`/`index_directory`
        // tool schemas read it from here rather than each hardcoding their
        // own "cpp"/"gdscript" if-chain or enum array.
        std::string_view name;

        // File extensions this language claims, leading dot (e.g.
        // ".cpp") — consulted by Languages::find_by_extension,
        // DirectoryWalk.cpp's infer_language's one real caller. Declared
        // once per language instead of duplicated as a hardcoded
        // if-chain at the one call site that used to need it (which is
        // also how ".inl"/".ixx" were missing from the C++ list until
        // this field existed to name them explicitly).
        std::span<const std::string_view> extensions;

        // Node kinds worth recursing into (namespace/class/struct-shaped
        // things) — a container and its members both end up in the result,
        // linked via Symbol::parent_index.
        std::span<const std::string_view> container_kinds;

        // Of a container's `body` field's possible node kinds, which ones
        // are a plain wrapper list (so its *named children* are the members
        // directly) rather than a single node to recurse into as one more
        // child. C++'s `declaration_list`/`field_declaration_list` and
        // GDScript's `class_body` are all list kinds; C++'s unbraced
        // `extern "C" void f();` form is the one known case where `body`
        // is a single declaration instead.
        std::span<const std::string_view> list_body_kinds;

        // Container kinds whose members are found by
        // walking the container node's OWN named children directly,
        // instead of through a `body` FIELD: markdown's `section` has no
        // `body` field at all (verified against the grammar's own
        // node-types.json — `section`'s `fields` object is empty, its
        // children are purely positional: nested `section`s sit alongside
        // `paragraph`/`fenced_code_block`/etc. as plain siblings).
        // Semantically `list_body_kinds` without the body hop. Empty for
        // every language whose containers expose a real `body` field
        // (cpp/gdscript/rust/typescript/tsx/java, unchanged — this is
        // genuinely new machinery, not a behavior change).
        std::span<const std::string_view> positional_container_kinds;

        // Kinds that `collect_symbols` does NOT record as
        // a symbol at all: instead of the normal container recursion (which
        // records itself, then recurses into a `body` FIELD only), a
        // transparent node is skipped entirely and its NAMED CHILDREN are
        // visited with the CURRENT parent_index unchanged — as if the
        // wrapper weren't there. TypeScript's dominant top-level shape,
        // `export function foo() {}`, is an `export_statement` node whose
        // payload sits behind a `declaration` field, not `body`; `const foo
        // = () => {}` is a `lexical_declaration` with no field at all
        // wrapping its `variable_declarator`. Neither fits the container
        // machinery, and both are exactly what transparency is for. Empty
        // for cpp/gdscript/rust — those languages' containers all expose
        // real `body` fields, so this is genuinely new machinery, not a
        // behavior change.
        std::span<const std::string_view> transparent_kinds;

        // True for languages where the file itself is an implicit container
        // with no real tree-sitter node of its own (GDScript: top-level
        // members come straight out of `source`'s children, no wrapping
        // class node). When true, Parser::parse_symbols synthesizes one
        // Kaarne-only root Symbol so every top-level member still gets a real
        // `parent_index` instead of `nullopt`. False for C++, where
        // top-level really does mean parent-less.
        bool has_implicit_root_container = false;

        // Which node kinds are worth persisting to symbol_current/FTS/
        // embedding — a real, named, code-bearing declaration, not a
        // comment, `#include`, access specifier, or GDScript directive
        // (extends/class_name/annotation). Consulted only at the
        // SymbolStore/index boundary (see SymbolStore.cpp's index_file) —
        // `parse` deliberately keeps showing every collected node
        // unfiltered, since it's a dry-run inspection tool, not the
        // storage path.
        //
        // Deliberately an allow-list, not a deny-list: an allow-list fails
        // toward *missing* a kind (visible — it just doesn't show up as a
        // symbol yet), a deny-list fails toward *silently indexing* one the
        // next grammar update introduces (invisible).
        //
        // A kind not in this list can still get a `symbol`/`symbol_occurrence`
        // historical row if something else's `parent_index` points to it —
        // see index_file's `is_parent_anchor` pass — but never a
        // symbol_current/FTS/embedding row, and a *named* container kind
        // (e.g. a real namespace) belongs in BOTH container_kinds and here;
        // an unnamed one (an anonymous namespace) still recurses via
        // container_kinds but never becomes a real symbol via the name
        // check applied alongside this list.
        std::span<const std::string_view> indexable_kinds;

        // The tree-sitter grammar's own pinned version (the CPMAddPackage
        // GIT_TAG, injected via CMake as
        // KAARNE_TS_<LANG>_GRAMMAR_VERSION) — SymbolStore.cpp's extraction
        // cache keys on this per language; declared here instead of a
        // second cpp/gdscript ternary living next to the first one.
        std::string_view grammar_version;

        // The field names `extract_name` tries, in
        // order, to find a node's name. Was a hardcoded "name" then
        // "declarator" chain; per-language data now because Rust's
        // `impl_item` has neither — it names itself via a `type` field
        // (the implemented type: `impl Foo` -> "Foo", `impl Trait for Foo`
        // -> still "Foo", trait identity stays out of the name so
        // `Foo::method` qualified names keep working, which is what people
        // actually search). cpp: {"name","declarator"} (unchanged — this
        // pass makes zero existing languages' output differ).
        // gdscript: {"name"}. rust: {"name","type"}.
        // typescript/tsx: {"name"}.
        std::span<const std::string_view> name_fields;

        // The string `compute_qualified_name` joins a
        // named ancestor chain with. Was a hardcoded "::"; TypeScript users
        // type `Foo.bar`, not `Foo::bar` (JS/TS has no "::" concept at
        // all), so alien "::" qualified names would never match what
        // anyone searches for. cpp/rust: "::". gdscript: "." (an EXISTING-
        // language change, made now rather than deferred; it rides
        // the same extractor bump as C++ enumerator indexing).
        // typescript/tsx: ".".
        std::string_view qualified_name_separator = "::";

        // A file-scoped package/module declaration node kind
        // (Java's `package_declaration`), empty for every language without
        // one. When non-empty, Parser::parse_symbols scans the root's
        // direct children for one, and if found, prefixes its name onto
        // EVERY symbol's `qualified_name` in that file (`Foo` ->
        // `com.foo.Foo`) — needed because Java's own qualified imports
        // (`import com.foo.Bar;`) are always package-qualified text, and
        // without this prefix an exact `qualified_name` match against that
        // text could never succeed (see ImportSpec below, the reason this
        // exists). `package_declaration` has NO fields at all (verified
        // against node-types.json — its name is a plain positional child,
        // same shape as `import_declaration`), so this can't reuse a
        // field-based lookup the way `name_fields` does.
        std::string_view package_kind;

        // One call-expression node kind, plus how to find
        // its callee: a field name on the call node itself (`function` for
        // C++/Rust/TS call_expression), or empty meaning positional (the
        // call node's first named child — GDScript's `call`/`attribute_call`
        // expose no field for it at all). Once the callee node is found,
        // `resolve_name_leaf` (the same unwrap machinery `extract_name`
        // already uses for symbol names) walks it down to its actual name
        // text — this is why `field_expression`/`member_expression` (method
        // receivers) and `generic_function` (turbofish) needed new special
        // cases there rather than a second unwrap mechanism just for calls.
        struct CallKindSpec
        {
            std::string_view kind;
            std::string_view callee_field; // empty = positional
        };
        std::span<const CallKindSpec> call_kinds;

        // Kinds whose `body` field gets walked for call
        // sites once `collect_symbols` records the symbol itself (the src
        // of every call edge originating there). Deliberately NOT the same
        // set as `indexable_kinds`: a plain field/const/type declaration
        // has no body worth scanning. v1 scope, stated plainly: only kinds
        // whose OWN node exposes a real `body` field directly — an arrow
        // function's body lives behind `variable_declarator.value`, one
        // more hop away, and isn't scanned this pass (a stated limitation,
        // not a silent gap — TypeScript's `const foo = () => bar()` won't
        // yet produce a call edge from `foo`).
        std::span<const std::string_view> callable_kinds;

        // A top-level node kind that names an include
        // target (C++'s `preproc_include`, whose `path` field is the
        // target text verbatim — string_literal or system_lib_string,
        // never leaf-resolved the way a call's callee is, just taken
        // as-is). Empty for gdscript/rust/typescript/tsx — none of them
        // have a top-level include DIRECTIVE the way C++ does.
        std::span<const CallKindSpec> include_kinds; // reuses CallKindSpec's shape: kind + field name, same "verbatim field text" extraction as calls minus the leaf-unwrap step

        // The other half of include_kinds: a CALL whose resolved callee name
        // is one of these is an include, not (only) a call: GDScript's
        // preload()/load() are ordinary call_kinds-matching nodes, not a
        // top-level directive like C++'s preproc_include, so they can't
        // live in include_kinds above. collect_calls checks a matched
        // call's leaf callee text against this list (never a hardcoded
        // "preload"/"load" string in the parser itself — data, not a
        // parser branch) and, when it matches and
        // the call has exactly one string-literal argument, records that
        // argument's raw text (quotes included, same verbatim convention
        // as include_target elsewhere) as CallSite::include_target.
        // Empty for every language without this pattern.
        std::span<const std::string_view> include_call_names;

        // A container's base-class clause: a wrapper node
        // (`clause_kind`, e.g. C++'s `base_class_clause`) found among a
        // container symbol's own children (NOT a field — verified against
        // the grammar: base_class_clause sits alongside a container's
        // `body` field as a plain child), whose own named children
        // matching `base_name_kinds` (type_identifier/qualified_identifier/
        // template_type for C++) are the base names themselves —
        // access_specifier/attribute_declaration siblings in the same
        // clause are noise, filtered out by the kind check. Multiple
        // matches (multiple inheritance) are all collected, not just the
        // first. v1 scope: GDScript's `extends_statement` is a documented
        // gap, not implemented this pass — its base name sits behind a
        // `type` field on a DIFFERENT container path (class_definition's
        // own `extends` field, or class_name_statement's for the
        // synthesized file-root class) that needed dedicated wiring which
        // didn't land in time. Empty for gdscript/rust/typescript/tsx as a
        // result — genuinely absent, not silently unsupported.
        //
        // Extended for Java, which has THREE
        // attachment shapes across two declaration kinds (verified against
        // node-types.json), where C++ only ever had one:
        //   - `field_name` (NEW, empty preserves today's C++ behavior
        //     exactly): non-empty means "fetch this FIELD via
        //     ts_node_child_by_field_name" instead of scanning the
        //     container's own children for `clause_kind` — Java's
        //     `class_declaration.superclass`/`.interfaces` are real fields,
        //     unlike C++'s positional `base_class_clause`.
        //   - `unwrap_kind` (NEW, empty preserves today's behavior exactly):
        //     non-empty means the found clause node isn't itself where
        //     `base_name_kinds` lives — descend into its one child of this
        //     kind first. Needed because Java's `interfaces` field resolves
        //     to a `super_interfaces` wrapper whose own child is `type_list`
        //     (the actual base names are ITS children, one level deeper
        //     than C++'s single-wrapper `base_class_clause`); same for
        //     `interface_declaration`'s positional `extends_interfaces`,
        //     which also wraps a `type_list`.
        // Three Java entries result: superclass (field_name="superclass",
        // no unwrap — its wrapper's own child already IS the type),
        // interfaces (field_name="interfaces", unwrap_kind="type_list"),
        // extends_interfaces (clause_kind="extends_interfaces" — positional,
        // same shape as C++ — unwrap_kind="type_list").
        struct InheritsSpec
        {
            std::string_view clause_kind;
            std::string_view field_name;
            std::string_view unwrap_kind;
            std::span<const std::string_view> base_name_kinds;
        };
        std::span<const InheritsSpec> inherits_kinds;

        // A top-level, file-scoped import statement
        // (Java's `import_declaration`). Deliberately NOT `CallKindSpec`'s
        // shape: verified against node-types.json that `import_declaration`
        // (like `package_declaration`) has NO fields at all — its package/
        // class name and an optional wildcard marker are both plain,
        // positional, multiple:true children, so extraction has to scan
        // children by kind rather than fetch a field. `name_child_kinds` is
        // the set to look for the target text in (`scoped_identifier` for
        // `import com.foo.Bar;`, bare `identifier` for a single-segment
        // `import Foo;`); `skip_if_child_kind` names the sibling kind that
        // marks a wildcard import (`import com.foo.*;`'s `asterisk` node) —
        // present means "park this one, no single class to resolve against"
        // (same treatment as
        // GDScript's `preload()`/`load()` gap: a documented v1 limitation,
        // not a silent one).
        //
        // Imports are attached to every TOP-LEVEL container symbol in the
        // file (Parser::parse_symbols, not collect_symbols) — a compilation
        // unit's imports belong to whatever types it declares, closer to a
        // `calls` edge targeting a container symbol than to C++'s
        // `includes`.
        // See Symbol::import_targets for the actual attachment point.
        // Empty for every language but Java.
        struct ImportSpec
        {
            std::string_view kind;
            std::span<const std::string_view> name_child_kinds;
            std::string_view skip_if_child_kind;
        };
        std::span<const ImportSpec> import_kinds;

        // Markdown-only body FTS: when true, IndexFile.cpp's insert_symbol_fts call also
        // indexes the symbol's own `text` (its full byte-range slice,
        // already computed) into `symbol_fts`'s body column, so a phrase
        // in prose *under* a heading is lexically searchable, not just the
        // heading name itself. False for every code language — indexing
        // C++ function bodies into FTS would change code-search semantics
        // and noise floor for everyone, a much bigger decision than docs
        // need. True only for markdown.
        bool index_body_in_fts = false;

        // The coarse token classifier's per-language
        // data: NAMED node kinds classified as comment/string/number
        // (data lists, never parser branches).
        // Anonymous tokens need no data at all: alphabetic → keyword,
        // else punctuation, the one language-agnostic trick that gets
        // `if`/`return`/`fn` in every grammar with zero query files.
        // Empty spans (markdown) mean "no token layer" — prose stays
        // prose. Consulted only by Parser::collect_highlight_tokens.
        std::span<const std::string_view> comment_kinds;
        std::span<const std::string_view> string_kinds;
        std::span<const std::string_view> number_kinds;
    };
} // namespace kaarne::Parsing

namespace kaarne::Parsing::Languages
{
    // Each tree-sitter grammar exports a single `const TSLanguage*` factory
    // function with C linkage (`tree_sitter_<lang>`, by convention). This
    // header hides that per-grammar detail (plus its node-type vocabulary)
    // behind one function per supported language, so Parser::create() never
    // needs to know grammar symbol names or node-type strings directly.
    LanguageSpec cpp();
    LanguageSpec gdscript();
    LanguageSpec rust();
    LanguageSpec typescript();
    LanguageSpec tsx();
    LanguageSpec java();
    LanguageSpec markdown();

    // Every supported language, in declaration order — the static
    // interface the rest of Kaarne should query instead of hardcoding a
    // "cpp"/"gdscript" if-chain or enum array at each call site (marked
    // TODOs: SymbolStore.cpp's `index_file`,
    // DirectoryWalk.cpp's `infer_language`, Server.cpp's tool schemas).
    // Adding a third language means adding one entry here; find_by_name,
    // find_by_extension, and every consumer below pick it up
    // automatically. Returned by value (two cheap struct-of-spans, not an
    // allocation) rather than a static container, since LanguageSpec
    // holds a `const TSLanguage*` obtained by calling into the grammar's
    // own factory function — not something safe to cache as a global
    // static ahead of that call ever running.
    std::array<LanguageSpec, 7> all();

    // nullopt means genuinely unsupported — the same "absence is a
    // normal answer" convention the rest of Kaarne already uses (e.g.
    // Storage::find_repo_id), not a caller mistake worth a special error
    // path of its own.
    [[nodiscard]] std::optional<LanguageSpec> find_by_name(std::string_view name);
    [[nodiscard]] std::optional<LanguageSpec> find_by_extension(std::string_view extension);
} // namespace kaarne::Parsing::Languages
