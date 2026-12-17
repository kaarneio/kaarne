// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Parsing/Languages.hpp"

#include <algorithm>
#include <cctype>

extern "C"
{
    const TSLanguage* tree_sitter_cpp(void);
    const TSLanguage* tree_sitter_gdscript(void);
    const TSLanguage* tree_sitter_rust(void);
    const TSLanguage* tree_sitter_typescript(void);
    const TSLanguage* tree_sitter_tsx(void);
    const TSLanguage* tree_sitter_java(void);
    const TSLanguage* tree_sitter_markdown(void);
}

// Injected by CMakeLists.txt from the same GIT_TAG values used to fetch
// each grammar (see Storage/SymbolStore.cpp's own extraction cache, the
// one consumer of LanguageSpec::grammar_version). Fallback definitions
// here only guard a standalone build of this file outside the real
// CMakeLists.txt target — the real Kaarne target always gets the real
// values.
#ifndef KAARNE_TS_CPP_GRAMMAR_VERSION
#define KAARNE_TS_CPP_GRAMMAR_VERSION "unknown"
#endif
#ifndef KAARNE_TS_GDSCRIPT_GRAMMAR_VERSION
#define KAARNE_TS_GDSCRIPT_GRAMMAR_VERSION "unknown"
#endif
#ifndef KAARNE_TS_RUST_GRAMMAR_VERSION
#define KAARNE_TS_RUST_GRAMMAR_VERSION "unknown"
#endif
#ifndef KAARNE_TS_TYPESCRIPT_GRAMMAR_VERSION
#define KAARNE_TS_TYPESCRIPT_GRAMMAR_VERSION "unknown"
#endif
#ifndef KAARNE_TS_JAVA_GRAMMAR_VERSION
#define KAARNE_TS_JAVA_GRAMMAR_VERSION "unknown"
#endif
#ifndef KAARNE_TS_MARKDOWN_GRAMMAR_VERSION
#define KAARNE_TS_MARKDOWN_GRAMMAR_VERSION "unknown"
#endif

namespace kaarne::Parsing::Languages
{
    namespace
    {
        // .inl/.ixx were missing here until LanguageSpec grew a real
        // `extensions` field to name them against.
        constexpr std::string_view cpp_extensions[] = {
            ".cpp", ".cc", ".cxx", ".hpp", ".hh", ".hxx", ".h", ".inl", ".ixx",
        };

        constexpr std::string_view gdscript_extensions[] = {".gd"};

        // Namespace/class/struct, plus extern "C" (linkage_specification),
        // plus enum (enumerators are now indexed; enum_specifier
        // recurses into its enumerator_list the same way a class recurses
        // into its declaration_list). Verified against tree-sitter-cpp
        // v0.23.4's node-types.json: enum_specifier's `body` field is
        // `enumerator_list`, exactly the existing container/body shape.
        constexpr std::string_view cpp_container_kinds[] = {
            "namespace_definition",
            "class_specifier",
            "struct_specifier",
            "linkage_specification",
            "enum_specifier",
        };

        constexpr std::string_view cpp_list_body_kinds[] = {
            "declaration_list",
            "field_declaration_list",
            "enumerator_list",
        };

        // cpp's name lookup is unchanged from before this
        // field existed — "name" first, then "declarator" — so this
        // makes zero existing C++ output differ (no
        // extractor bump attributable to this line alone).
        constexpr std::string_view cpp_name_fields[] = {"name", "declarator"};

        // Verified against tree-sitter-cpp v0.23.4's
        // node-types.json: call_expression's callee sits behind a
        // "function" field (which can itself be a field_expression for
        // `obj.method()`/`ptr->method()` — resolve_name_leaf's own new
        // special case handles that unwrap).
        constexpr LanguageSpec::CallKindSpec cpp_call_kinds[] = {
            {"call_expression", "function"},
        };
        constexpr std::string_view cpp_callable_kinds[] = {"function_definition"};

        // Verified against tree-sitter-cpp v0.23.4's
        // node-types.json: preproc_include's target sits behind a "path"
        // field, resolving to string_literal ("Foo.hpp") or
        // system_lib_string (<vector>) — either way, taken verbatim, no
        // leaf-unwrap (see collect_symbols' own comment on why).
        constexpr LanguageSpec::CallKindSpec cpp_include_kinds[] = {
            {"preproc_include", "path"},
        };

        // Verified against tree-sitter-cpp v0.23.4's
        // node-types.json: base_class_clause has NO fields of its own
        // (`"fields": {}`), only a positional, `multiple: true` children
        // list mixing `access_specifier` (public/private/protected) and
        // `attribute_declaration` noise in with the actual base-name nodes
        // (`type_identifier`, `qualified_identifier` for `NS::Base`,
        // `template_type` for `Base<T>`) — every one of the three kept
        // here, everything else filtered out by the kind check.
        constexpr std::string_view cpp_base_name_kinds[] = {
            "type_identifier",
            "qualified_identifier",
            "template_type",
        };
        // Designated initializers, not positional — InheritsSpec grew
        // `field_name`/`unwrap_kind` fields for Java,
        // and a positional `{"base_class_clause", cpp_base_name_kinds}`
        // would now silently land `cpp_base_name_kinds` in `field_name`
        // (the struct's 2nd member) instead of `base_name_kinds` (the 4th).
        constexpr LanguageSpec::InheritsSpec cpp_inherits_kinds[] = {
            {.clause_kind = "base_class_clause", .base_name_kinds = cpp_base_name_kinds},
        };

        // Every node kind that occurs in C++ source, split by whether it's a
        // named, code-bearing declaration. Excluded and why: `comment`
        // (never named), `preproc_include`/`preproc_call`/`preproc_ifdef`
        // (directives, not declarations — preproc_ifdef's "name" is the
        // macro it tests, not its own identity), `access_specifier` (never
        // named), `template_declaration` (never itself a Symbol —
        // "C++ template_declaration transparency" gave it its own
        // hardcoded unwrap in TreeSitterParser.cpp's collect_symbols,
        // splicing the "template <...>" preamble onto whatever real
        // declaration it wraps rather than leaving that declaration
        // invisible, which is what happens without the unwrap — same
        // "wrapper contributes no row of its own" shape container_kinds
        // membership isn't needed for).
        //
        // `enumerator` is indexed: enum values are searched often enough
        // ("where is CompletedWithWarnings handled") that they deserve their
        // own row, matching the same treatment Rust's `enum_variant` gets.
        constexpr std::string_view cpp_indexable_kinds[] = {
            "namespace_definition", // container; real only when named (anonymous namespaces excluded via the name check)
            "class_specifier",      // container
            "struct_specifier",     // container
            "linkage_specification", // container; in practice always unnamed (extern "C"), included for consistency
            "function_definition",
            "field_declaration",
            "declaration",
            "enum_specifier",
            "alias_declaration",
            "enumerator",
        };

        // GDScript has no namespaces — the file itself is the implicit
        // class (see the GDScript Support plan's "one real mismatch"), so
        // only inner classes are a real container node.
        constexpr std::string_view gdscript_container_kinds[] = {
            "class_definition",
        };

        // class_body's named children are exactly the class's members
        // (verified against the grammar's own inner_class.txt test corpus),
        // same shape as C++'s declaration_list.
        constexpr std::string_view gdscript_list_body_kinds[] = {
            "class_body",
        };

        constexpr std::string_view gdscript_name_fields[] = {"name"};

        // Verified against tree-sitter-gdscript's own
        // node-types.json: `call` (bare `foo()`) exposes only an
        // "arguments" field, no callee field at all — genuinely
        // positional, first named child. `attribute_call` (the tail of a
        // `obj.method()` chain — the outer node at that call site is
        // `attribute`, wrapping this nested `attribute_call`) is the SAME
        // shape: one "arguments" field, one plain "identifier" child (the
        // method name) — no special unwrap needed, `attribute` itself is
        // simply not a call_kind, so the recursive walk passes straight
        // through it and finds `attribute_call` wherever it's nested.
        constexpr LanguageSpec::CallKindSpec gdscript_call_kinds[] = {
            {"call", ""},
            {"attribute_call", ""},
        };
        constexpr std::string_view gdscript_callable_kinds[] = {"function_definition"};

        // preload()/load() are ordinary `call` nodes
        // (verified against the vendored grammar's node-types.json: no
        // dedicated "preload" node exists at all), so they ride
        // include_call_names instead of include_kinds. Both take exactly
        // one argument in real GDScript usage; a call with any other
        // argument shape (0, 2+, a non-string expression) simply produces
        // no include_target — collect_calls' own check, not a data list
        // concern.
        constexpr std::string_view gdscript_include_call_names[] = {"preload", "load"};

        // Verified against node-types.json, and NOT what
        // the C++ base_class_clause shape suggested at first glance:
        // class_definition has a real `extends` FIELD (whose value is an
        // extends_statement node) — not a positional child to scan for,
        // the way C++'s base_class_clause is. extends_statement itself
        // has no fields, only a positional child: a `type` node for the
        // common `extends Node2D` form (or `string`/`get_node` for the
        // rarer `extends "res://Base.gd"` / `extends $SomeNode` forms,
        // which contribute nothing here — honestly unresolved, not
        // guessed at). `type` in turn wraps an `identifier` (or
        // `attribute`/`subscript` for qualified/generic forms, also not
        // handled this pass) — two hops from the field to a name, so
        // both `field_name` (class_definition -> extends_statement) and
        // `unwrap_kind` (extends_statement -> its `type` child) are
        // needed, exactly the two-step shape built for Java.
        constexpr std::string_view gdscript_base_name_kinds[] = {"identifier"};
        constexpr LanguageSpec::InheritsSpec gdscript_inherits_kinds[] = {
            {.clause_kind = "", .field_name = "extends", .unwrap_kind = "type", .base_name_kinds = gdscript_base_name_kinds},
        };

        // Verified against a real 897-file GDScript project fixture
        // Excluded and why: `comment` (never named),
        // `extends_statement` (a directive naming a base class, never
        // named itself), `class_name_statement` (its text is already
        // folded into the synthesized `gdscript_file` root's own `name` —
        // see TreeSitterParser.cpp — so including it too would duplicate
        // the same class identity as two rows), `annotation` (`@export`
        // etc., never named), `region_start`/`region_end` (folding
        // markers, never named), `expression_statement`/`for_statement`/
        // `return_statement` (control flow / bare expressions at the top
        // level, never named in this corpus).
        constexpr std::string_view gdscript_indexable_kinds[] = {
            "gdscript_file", // the synthesized per-file root — real only when a class_name_statement gave it a name; GDScript's analog of a named class
            "class_definition", // container
            "function_definition",
            "variable_statement",
            "const_statement",
            "signal_statement",
            "enum_definition",
            "constructor_definition",
        };

        constexpr std::string_view rust_extensions[] = {".rs"};

        // mod/impl/trait/struct/enum/extern-block, every
        // one of which carries a real `body` field (verified against
        // TreeSitterParser.cpp's contract and tree-sitter-rust's own
        // grammar).
        constexpr std::string_view rust_container_kinds[] = {
            "mod_item",
            "impl_item",
            "trait_item",
            "struct_item",
            "enum_item",
            "foreign_mod_item",
        };

        constexpr std::string_view rust_list_body_kinds[] = {
            "declaration_list",           // mod/impl/trait/foreign_mod
            "field_declaration_list",     // struct (named fields)
            "ordered_field_declaration_list", // struct (tuple fields)
            "enum_variant_list",
        };

        // "type" is the fallback that names an
        // `impl_item`: `impl_item` has neither `name` nor `declarator`,
        // only `type` (the implemented type) and optional `trait`. Naming
        // the block after `type` alone (`impl Display for Foo` -> "Foo",
        // trait identity left out) is what keeps `Foo::method` qualified
        // names working.
        constexpr std::string_view rust_name_fields[] = {"name", "type"};

        // Verified against tree-sitter-rust v0.24.2's
        // node-types.json, correcting the doc's own unverified guess:
        // there is NO separate `method_call_expression` in this grammar
        // version — `obj.method()` is a plain `call_expression` whose
        // "function" field resolves to a `field_expression` (identical
        // shape to C++'s method calls; the same resolve_name_leaf case
        // handles both). `macro_invocation`'s callee sits behind a
        // "macro" field (`foo!()` or a path-qualified `std::vec::Vec!()`
        // shape, hence `scoped_identifier` joining TreeSitterParser.cpp's
        // leaf-kind list alongside this doc's other Rust findings).
        constexpr LanguageSpec::CallKindSpec rust_call_kinds[] = {
            {"call_expression", "function"},
            {"macro_invocation", "macro"},
        };
        constexpr std::string_view rust_callable_kinds[] = {"function_item"};

        // As proposed — the six containers (impl named via
        // the name-field fix; foreign_mod_item included for consistency with
        // C++'s linkage_specification, in practice always unnamed) plus
        // every other real declaration kind. `enum_variant` is IN, the same
        // way as C++'s `enumerator` (enum values are searched often enough to deserve
        // their own row). Subject to the real-corpus correction pass
        // (validation step) the same way C++/GDScript's lists both were.
        constexpr std::string_view rust_indexable_kinds[] = {
            "mod_item",
            "impl_item",
            "trait_item",
            "struct_item",
            "enum_item",
            "foreign_mod_item",
            "function_item",
            "function_signature_item",
            "const_item",
            "static_item",
            "type_item",
            "macro_definition",
            "field_declaration",
            "enum_variant",
        };

        // TypeScript's grammar parses plain
        // JavaScript (a syntactic superset), and upstream documents the TSX
        // grammar as the JS-with-JSX choice — mapping .js/.jsx here makes
        // Kaarne's own web/ dashboard indexable, immediate dogfood value. A
        // .js file with rare JS-only or Flow-only constructs may parse with
        // has_error — reported honestly like any other parse, not hidden.
        constexpr std::string_view typescript_extensions[] = {".ts", ".mts", ".cts", ".js", ".mjs", ".cjs"};
        constexpr std::string_view tsx_extensions[] = {".tsx", ".jsx"};

        // Verified field-for-field against
        // tree-sitter-typescript v0.23.2's node-types.json,
        // identical in both the typescript/ and tsx/ grammars (spot-checked):
        // class_declaration/abstract_class_declaration -> class_body,
        // interface_declaration -> interface_body, enum_declaration ->
        // enum_body, internal_module -> statement_block (optional — a
        // body-less `declare namespace Foo;` has no `body` field at all,
        // which the existing null-body short-circuit already handles).
        constexpr std::string_view typescript_container_kinds[] = {
            "class_declaration",
            "abstract_class_declaration",
            "interface_declaration",
            "enum_declaration",
            "internal_module",
        };

        constexpr std::string_view typescript_list_body_kinds[] = {
            "class_body",
            "interface_body",
            "enum_body",
            "statement_block",
        };

        // The wrapper problem's fix. Verified: none of
        // these four expose the wrapped declaration behind a `body` field
        // (export_statement's payload sits behind `declaration`;
        // lexical_declaration/variable_declaration/ambient_declaration have
        // NO fields at all — their payload is a bare named child). The
        // transparent mechanism visits every named child regardless of
        // field, so all four unwrap correctly without per-field logic, and
        // `export const foo = ...` (export_statement wrapping
        // lexical_declaration) unwraps through both layers via ordinary
        // recursion.
        constexpr std::string_view typescript_transparent_kinds[] = {
            "export_statement",
            "lexical_declaration",
            "variable_declaration",
            "ambient_declaration",
        };

        constexpr std::string_view typescript_name_fields[] = {"name"};

        // Verified against tree-sitter-typescript
        // v0.23.2's node-types.json (both typescript/ and tsx/ share this
        // shape): call_expression's callee sits behind "function", which
        // resolves to `member_expression` for `obj.method()` — the
        // "property" field is what resolve_name_leaf's new special case
        // extracts. `new_expression`'s callee sits behind "constructor".
        constexpr LanguageSpec::CallKindSpec typescript_call_kinds[] = {
            {"call_expression", "function"},
            {"new_expression", "constructor"},
        };

        // Only kinds whose OWN node exposes a real `body`
        // field directly (verified: function_declaration/
        // generator_function_declaration/method_definition all do, each
        // -> statement_block). `variable_declarator` (arrow functions,
        // `const foo = () => {}`) is deliberately NOT here — its body
        // lives one hop further behind `.value`, out of this pass's
        // stated v1 scope (see LanguageSpec::callable_kinds).
        constexpr std::string_view typescript_callable_kinds[] = {
            "function_declaration",
            "generator_function_declaration",
            "method_definition",
        };

        // The five containers + every other real
        // declaration kind that survives the transparent unwrap.
        // `variable_declarator` is what makes `const foo = () => {}`
        // indexable once `lexical_declaration` is unwrapped around it —
        // its kind string in results is honestly `variable_declarator`,
        // not a synthesized "function"; a destructured declarator
        // (`const {a,b} = x`) still ends up unnamed (its `name` field is
        // `array_pattern`/`object_pattern`, not a leaf) and so is
        // correctly excluded by the name check that gates persistence
        // alongside this list, with zero extra logic needed.
        constexpr std::string_view typescript_indexable_kinds[] = {
            "class_declaration",
            "abstract_class_declaration",
            "interface_declaration",
            "enum_declaration",
            "internal_module",
            "function_declaration",
            "generator_function_declaration",
            "method_definition",
            "public_field_definition",
            "type_alias_declaration",
            "variable_declarator",
        };

        constexpr std::string_view java_extensions[] = {".java"};

        // Verified against tree-sitter-java v0.23.5's
        // node-types.json: the five real declaration kinds,
        // each with a required `body` field, plus `enum_constant` — the
        // one container that ISN'T a top-level declaration kind (it's a
        // sibling inside `enum_body`), included here because it carries
        // its own OPTIONAL `body` field (-> class_body, the `RED { ... }`
        // anonymous-body shape) that the existing null-body short-circuit
        // already handles gracefully when absent (the common case, a bare
        // `RED,`).
        constexpr std::string_view java_container_kinds[] = {
            "class_declaration",
            "interface_declaration",
            "enum_declaration",
            "record_declaration",
            "annotation_type_declaration",
            "enum_constant",
        };

        // Corrected against node-types.json during
        // implementation: an earlier proposal excluded `enum_body` from
        // this list; verified instead
        // that `enum_body`'s direct children are ONLY `enum_constant` and
        // an optional single `enum_body_declarations` wrapper — both need
        // ordinary flat-list treatment, so `enum_body` belongs here after
        // all. `enum_body_declarations` itself is NOT a list_body_kind (it
        // is never any container's own `body` field target) — its own
        // children (fields/methods declared after the enum's `;`) are
        // unwrapped via `transparent_kinds` below instead, so they attach
        // directly to the enum, not to a synthesized wrapper symbol.
        constexpr std::string_view java_list_body_kinds[] = {
            "class_body",
            "interface_body",
            "annotation_type_body",
            "enum_body",
        };

        // See java_list_body_kinds above: `enum_body_declarations` is a plain flat wrapper (its own
        // children are field_declaration/method_declaration/... directly,
        // the same kind set as class_body) with no field of its own linking
        // it to the enum; skipping it here means its members are visited
        // with the enum's OWN parent_index, exactly as if they'd been
        // direct `enum_body` children.
        constexpr std::string_view java_transparent_kinds[] = {
            "enum_body_declarations",
        };

        // Sufficient for every named declaration kind:
        // verified every container above keeps its own `identifier` in a
        // dedicated `name` field regardless of generics (`class Box<T>`
        // still has `name` = "Box", type_parameters is an independent
        // field). "declarator" is the fallback that makes
        // `field_declaration`/`constant_declaration` resolve at all — both
        // have NO `name` field, only a `"multiple": true` `declarator`
        // field (the multi-declarator fan-out fix this rides
        // in alongside).
        constexpr std::string_view java_name_fields[] = {"name", "declarator"};

        // Verified against tree-sitter-java v0.23.5's
        // node-types.json, correcting an earlier
        // unverified guess: `method_invocation`'s callee sits behind a
        // REQUIRED "name" field, already a terminal `identifier` — unlike
        // C++/Rust/TS, Java's grammar exposes the method name directly
        // regardless of receiver (`obj.method()`'s "object" field is a
        // separate, unrelated field, not something resolve_name_leaf needs
        // to unwrap through). `object_creation_expression` (`new Foo()`) is
        // NOT in that earlier proposal — added here because
        // it's the same mechanism at zero extra cost: its "type" field
        // resolves to `type_identifier`/`generic_type`/
        // `scoped_type_identifier`, all already leaf kinds (the exact set
        // `inherits_kinds`' base_name_kinds below also uses), so a
        // constructor call is captured as a call site for free.
        constexpr LanguageSpec::CallKindSpec java_call_kinds[] = {
            {"method_invocation", "name"},
            {"object_creation_expression", "type"},
        };

        // Every declaration kind with a real `body` field
        // of its own: method_declaration (-> block, optional/absent for
        // abstract/interface methods — the existing null-body
        // short-circuit already handles that), constructor_declaration
        // (-> constructor_body, required), compact_constructor_declaration
        // (-> block, required — the one record-only shape with no
        // `parameters` field at all).
        constexpr std::string_view java_callable_kinds[] = {
            "method_declaration",
            "constructor_declaration",
            "compact_constructor_declaration",
        };

        // Verified against node-types.json:
        // a base type in any of the three positions below resolves to one
        // of these three kinds (the same set `resolve_name_leaf` already
        // treats as terminal leaves — `is_name_leaf_kind`, TreeSitterParser
        // .cpp — for the `generic_type`/`scoped_type_identifier` case
        // added for Rust; base names are taken verbatim here regardless,
        // same "no leaf-unwrap" rule as C++'s own base_name_kinds).
        constexpr std::string_view java_base_name_kinds[] = {
            "type_identifier",
            "generic_type",
            "scoped_type_identifier",
        };

        // Three attachment shapes, verified against
        // node-types.json:
        //   1. superclass: class/record_declaration's `superclass` FIELD ->
        //      wrapper `superclass` node -> its own child IS the type, no
        //      further unwrap. enum_declaration has no such field — this
        //      entry simply finds nothing there, harmless (same "tried
        //      against every container, no-op when absent" pattern the
        //      loop already has).
        //   2. interfaces: class/record/enum_declaration's `interfaces`
        //      FIELD -> wrapper `super_interfaces` -> ITS child `type_list`
        //      -> type_list's children are the actual bases (multiple
        //      interfaces = multiple children) — one unwrap level deeper
        //      than #1, hence `unwrap_kind`.
        //   3. extends_interfaces: interface_declaration's own extends
        //      clause is POSITIONAL (a plain child, same shape as C++'s
        //      base_class_clause) -> `type_list` -> same one-level unwrap
        //      as #2.
        constexpr LanguageSpec::InheritsSpec java_inherits_kinds[] = {
            {.field_name = "superclass", .base_name_kinds = java_base_name_kinds},
            {.field_name = "interfaces", .unwrap_kind = "type_list", .base_name_kinds = java_base_name_kinds},
            {.clause_kind = "extends_interfaces", .unwrap_kind = "type_list", .base_name_kinds = java_base_name_kinds},
        };

        // `package_declaration`'s
        // name is a plain positional child (`identifier` or
        // `scoped_identifier`), never a field (verified: `"fields": {}`) —
        // see LanguageSpec::package_kind's own comment for why this exists
        // (Java imports are always package-qualified text; qualified_name
        // must be too, or they can never resolve).
        constexpr std::string_view java_package_kind = "package_declaration";

        // Verified against node-types.json:
        // `import_declaration` has NO fields (positional children mixing
        // `scoped_identifier`/`identifier` — the target — with an optional
        // `asterisk` marking a wildcard import). `scoped_identifier` tried
        // first since a multi-segment import (`import com.foo.Bar;`) is the
        // overwhelmingly common case; a bare `identifier` only occurs for a
        // single-segment import (`import Foo;`, a default-package class —
        // rare but legal).
        constexpr std::string_view java_import_name_child_kinds[] = {"scoped_identifier", "identifier"};
        constexpr LanguageSpec::ImportSpec java_import_kinds[] = {
            {.kind = "import_declaration", .name_child_kinds = java_import_name_child_kinds, .skip_if_child_kind = "asterisk"},
        };

        // Every mechanism now landed: call_kinds/
        // callable_kinds, inherits_kinds,
        // import_kinds — see java_call_kinds/
        // java_callable_kinds/java_inherits_kinds/java_import_kinds above,
        // each with its own KAARNE_EXTRACTOR_VERSION bump per the
        // per-mechanism convention.
        //
        // field_declaration/constant_declaration's
        // multi-valued `declarator` field fans out into one Symbol per
        // variable instead of silently keeping only the first
        // (TreeSitterParser.cpp's extract_names) — Java gets that behaviour
        // from day one rather than shipping with a known-broken
        // `int a, b, c;` case.
        constexpr std::string_view java_indexable_kinds[] = {
            "class_declaration",
            "interface_declaration",
            "enum_declaration",
            "record_declaration",
            "annotation_type_declaration",
            "enum_constant",
            "method_declaration",
            "constructor_declaration",
            "compact_constructor_declaration",
            "field_declaration",
            "constant_declaration",
        };

        constexpr std::string_view markdown_extensions[] = {".md", ".markdown"};

        // Verified against
        // tree-sitter-markdown v0.5.3's own node-types.json:
        // `section` is the ONLY container kind (headings nest by wrapping
        // deeper sections, not a level field) and it has NO `body` field
        // at all — its children (nested `section`, `paragraph`,
        // `fenced_code_block`, etc.) are purely positional, hence this
        // same span doing double duty as `positional_container_kinds`
        // below.
        constexpr std::string_view markdown_container_kinds[] = {"section"};

        // v1 indexes sections only: paragraphs/code
        // blocks/lists are section *content*, not symbols (a section's own
        // `text` already spans them, which is what gets embedded and
        // FTS'd). A preamble section with no heading is an
        // unnamed container — the anonymous-namespace precedent applies
        // verbatim (recursed, never a real symbol, via the existing
        // name-empty check `is_real_symbol` already applies alongside this
        // list).
        constexpr std::string_view markdown_indexable_kinds[] = {"section"};

        // The coarse highlighter's per-language kind
        // lists, every name verified against the vendored grammar's own
        // node-types.json (the standing verify-before-coding discipline).
        // Markdown deliberately has none: prose stays prose.
        constexpr std::string_view cpp_comment_kinds[] = {"comment"};
        constexpr std::string_view cpp_string_kinds[] = {
            "string_literal", "raw_string_literal", "concatenated_string", "char_literal", "system_lib_string"};
        constexpr std::string_view cpp_number_kinds[] = {"number_literal"};

        constexpr std::string_view gdscript_comment_kinds[] = {"comment"};
        constexpr std::string_view gdscript_string_kinds[] = {"string", "string_name"};
        constexpr std::string_view gdscript_number_kinds[] = {"integer", "float"};

        constexpr std::string_view rust_comment_kinds[] = {"line_comment", "block_comment", "doc_comment"};
        constexpr std::string_view rust_string_kinds[] = {"string_literal", "raw_string_literal", "char_literal"};
        constexpr std::string_view rust_number_kinds[] = {"integer_literal", "float_literal"};

        constexpr std::string_view typescript_comment_kinds[] = {"comment", "html_comment"};
        constexpr std::string_view typescript_string_kinds[] = {"string", "template_string"};
        constexpr std::string_view typescript_number_kinds[] = {"number"};

        constexpr std::string_view java_comment_kinds[] = {"line_comment", "block_comment"};
        constexpr std::string_view java_string_kinds[] = {"string_literal", "character_literal"};
        constexpr std::string_view java_number_kinds[] = {
            "decimal_integer_literal", "hex_integer_literal",     "octal_integer_literal",
            "binary_integer_literal",  "decimal_floating_point_literal", "hex_floating_point_literal"};

        // extensions were compared case-sensitively,
        // so `Foo.CPP`/`Bar.GD` (a real filename shape on Windows, and
        // legal anywhere) silently failed every match and fell through to
        // "unsupported file type" instead of being recognized. ASCII-only
        // (extensions here are ASCII literals; non-ASCII case-folding
        // isn't a concern for a fixed, code-owned extension list).
        [[nodiscard]] bool equals_ignore_case(std::string_view a, std::string_view b)
        {
            return a.size() == b.size() &&
                   std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
                       return std::tolower(x) == std::tolower(y);
                   });
        }
    } // namespace

    LanguageSpec cpp()
    {
        return LanguageSpec{
            .language = tree_sitter_cpp(),
            .name = "cpp",
            .extensions = cpp_extensions,
            .container_kinds = cpp_container_kinds,
            .list_body_kinds = cpp_list_body_kinds,
            .indexable_kinds = cpp_indexable_kinds,
            .grammar_version = KAARNE_TS_CPP_GRAMMAR_VERSION,
            .name_fields = cpp_name_fields,
            .qualified_name_separator = "::",
            .call_kinds = cpp_call_kinds,
            .callable_kinds = cpp_callable_kinds,
            .include_kinds = cpp_include_kinds,
            .inherits_kinds = cpp_inherits_kinds,
            .comment_kinds = cpp_comment_kinds,
            .string_kinds = cpp_string_kinds,
            .number_kinds = cpp_number_kinds,
        };
    }

    LanguageSpec gdscript()
    {
        return LanguageSpec{
            .language = tree_sitter_gdscript(),
            .name = "gdscript",
            .extensions = gdscript_extensions,
            .container_kinds = gdscript_container_kinds,
            .list_body_kinds = gdscript_list_body_kinds,
            .has_implicit_root_container = true,
            .indexable_kinds = gdscript_indexable_kinds,
            .grammar_version = KAARNE_TS_GDSCRIPT_GRAMMAR_VERSION,
            .name_fields = gdscript_name_fields,
            // "::" was never right for GDScript, it's just what C++ used
            // and nobody revisited.
            .qualified_name_separator = ".",
            .call_kinds = gdscript_call_kinds,
            .callable_kinds = gdscript_callable_kinds,
            .include_call_names = gdscript_include_call_names,
            .inherits_kinds = gdscript_inherits_kinds,
            .comment_kinds = gdscript_comment_kinds,
            .string_kinds = gdscript_string_kinds,
            .number_kinds = gdscript_number_kinds,
        };
    }

    LanguageSpec rust()
    {
        return LanguageSpec{
            .language = tree_sitter_rust(),
            .name = "rust",
            .extensions = rust_extensions,
            .container_kinds = rust_container_kinds,
            .list_body_kinds = rust_list_body_kinds,
            .indexable_kinds = rust_indexable_kinds,
            .grammar_version = KAARNE_TS_RUST_GRAMMAR_VERSION,
            .name_fields = rust_name_fields,
            .qualified_name_separator = "::",
            .call_kinds = rust_call_kinds,
            .callable_kinds = rust_callable_kinds,
            .comment_kinds = rust_comment_kinds,
            .string_kinds = rust_string_kinds,
            .number_kinds = rust_number_kinds,
        };
    }

    LanguageSpec typescript()
    {
        return LanguageSpec{
            .language = tree_sitter_typescript(),
            .name = "typescript",
            .extensions = typescript_extensions,
            .container_kinds = typescript_container_kinds,
            .list_body_kinds = typescript_list_body_kinds,
            .transparent_kinds = typescript_transparent_kinds,
            .indexable_kinds = typescript_indexable_kinds,
            .grammar_version = KAARNE_TS_TYPESCRIPT_GRAMMAR_VERSION,
            .name_fields = typescript_name_fields,
            .qualified_name_separator = ".",
            .call_kinds = typescript_call_kinds,
            .callable_kinds = typescript_callable_kinds,
            .comment_kinds = typescript_comment_kinds,
            .string_kinds = typescript_string_kinds,
            .number_kinds = typescript_number_kinds,
        };
    }

    LanguageSpec tsx()
    {
        return LanguageSpec{
            .language = tree_sitter_tsx(),
            .name = "tsx",
            .extensions = tsx_extensions,
            .container_kinds = typescript_container_kinds, // same kind lists, different grammar pointer (verified identical field shapes across both grammars)
            .list_body_kinds = typescript_list_body_kinds,
            .transparent_kinds = typescript_transparent_kinds,
            .indexable_kinds = typescript_indexable_kinds,
            .grammar_version = KAARNE_TS_TYPESCRIPT_GRAMMAR_VERSION, // one repo, one pin — correct despite sharing a string with typescript() above, since the cache key already includes the language name
            .name_fields = typescript_name_fields,
            .qualified_name_separator = ".",
            .call_kinds = typescript_call_kinds,
            .callable_kinds = typescript_callable_kinds,
            .comment_kinds = typescript_comment_kinds, // same grammar family, same vocabulary
            .string_kinds = typescript_string_kinds,
            .number_kinds = typescript_number_kinds,
        };
    }

    LanguageSpec java()
    {
        return LanguageSpec{
            .language = tree_sitter_java(),
            .name = "java",
            .extensions = java_extensions,
            .container_kinds = java_container_kinds,
            .list_body_kinds = java_list_body_kinds,
            .transparent_kinds = java_transparent_kinds,
            .indexable_kinds = java_indexable_kinds,
            .grammar_version = KAARNE_TS_JAVA_GRAMMAR_VERSION,
            .name_fields = java_name_fields,
            .qualified_name_separator = ".",
            .package_kind = java_package_kind,
            .call_kinds = java_call_kinds,
            .callable_kinds = java_callable_kinds,
            .inherits_kinds = java_inherits_kinds,
            .import_kinds = java_import_kinds,
            .comment_kinds = java_comment_kinds,
            .string_kinds = java_string_kinds,
            .number_kinds = java_number_kinds,
        };
    }

    LanguageSpec markdown()
    {
        return LanguageSpec{
            .language = tree_sitter_markdown(),
            .name = "markdown",
            .extensions = markdown_extensions,
            .container_kinds = markdown_container_kinds,
            .positional_container_kinds = markdown_container_kinds,
            .indexable_kinds = markdown_indexable_kinds,
            .grammar_version = KAARNE_TS_MARKDOWN_GRAMMAR_VERSION,
            // Sections read like paths, not scopes:
            // "Doc Title/Heading/Subheading", matching
            // how people cite doc sections, not "::"/"." scope syntax.
            .qualified_name_separator = "/",
            // name_fields can't express "my child
            // heading's field" (section has no field pointing at its
            // heading at all); left empty here on purpose — section
            // naming is TreeSitterParser.cpp's own hardcoded special case
            // (see extract_names), the same treatment GDScript's
            // constructor_definition already gets.
            //
            // markdown-only body FTS.
            .index_body_in_fts = true,
        };
    }

    std::array<LanguageSpec, 7> all()
    {
        return {cpp(), gdscript(), rust(), typescript(), tsx(), java(), markdown()};
    }

    std::optional<LanguageSpec> find_by_name(std::string_view name)
    {
        for (const auto& spec : all())
        {
            if (spec.name == name)
            {
                return spec;
            }
        }
        return std::nullopt;
    }

    std::optional<LanguageSpec> find_by_extension(std::string_view extension)
    {
        for (const auto& spec : all())
        {
            for (const auto& ext : spec.extensions)
            {
                if (equals_ignore_case(ext, extension))
                {
                    return spec;
                }
            }
        }
        return std::nullopt;
    }
} // namespace kaarne::Parsing::Languages
