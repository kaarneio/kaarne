// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Parsing/TreeSitterParser.hpp"

#include <tree_sitter/api.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <utility>

namespace kaarne::Parsing
{
    namespace
    {
        // Node kinds whose own source text directly IS a symbol's name, once
        // reached — stop unwrapping here. Covers every grammar at once:
        // GDScript's "name" field always points straight at a "name" leaf
        // (verified via its node-types.json — no unwrapping needed there);
        // the C++/Rust block is every terminal name-bearing kind reachable
        // via a "name"/"declarator"/"type" field (verified via each
        // grammar's own node-types.json, not guessed) — `identifier` and
        // `type_identifier` are shared verbatim by C++, Rust, and
        // TypeScript/TSX (all four grammars use the same terminal kind
        // names for a bare identifier), so they aren't duplicated per
        // language. `qualified_identifier`/`nested_namespace_specifier`/
        // `template_type`/`template_function`/`template_method` are
        // deliberately leaves too: their whole text (e.g. "Foo::bar",
        // "kaarne::Mcp", "foo<T>") is taken as-is rather than further
        // decomposed — Kaarne computes its own qualification from
        // `parent_index`, not from how the source spelled one out.
        // `property_identifier`/`private_property_identifier`
        // (verified against tree-sitter-typescript v0.23.2's
        // node-types.json) are TS/TSX's terminal kind for a method/field
        // name — a plain token, same shape as `identifier`, just a
        // different grammar-assigned kind string in that position.
        //
        // `generic_type`/`scoped_type_identifier` (not covered
        // by the plain fixture tests, which never happened to use a generic
        // or module-qualified impl target): Rust's `impl_item.type` field resolves to one of
        // these for `impl<R: Runtime> Foo<R>` / `impl foo::Bar`, and
        // neither was a leaf, so `resolve_name_leaf` fell through to
        // looking for a "declarator" field (which they don't have) and
        // returned null — every SUCH impl silently got an EMPTY name. Two
        // separate generic impls in the same real file (tauri's app.rs:
        // `impl<R: Runtime> Manager<R> for AppHandle<R>` and `... for
        // App<R>`) then both passed an empty qualified-name prefix to
        // their methods, so two identically-named, identically-signed
        // methods in DIFFERENT impls collided on symbol_id — a real
        // ingest failure (UNIQUE constraint on symbol_current), not a
        // cosmetic gap. Fixed the same way C++ already treats
        // `template_type`: the whole node text ("AppHandle<R>",
        // "foo::Bar") becomes the name AS-IS rather than decomposed —
        // consistent with the existing precedent, and it disambiguates
        // for free (AppHandle<R> != App<R>).
        // `scoped_identifier` (verified against tree-sitter-rust
        // v0.24.2's node-types.json): Rust's VALUE-position path
        // expression (`std::mem::swap`, `foo::bar`) — the sibling of
        // `scoped_type_identifier` above, but for calling/referencing a
        // path-qualified item rather than naming a type. Needed for call
        // sites: a `macro_invocation`'s `macro` field and a path-qualified
        // `call_expression`'s `function` field can both resolve to one of
        // these.
        //
        // `inline` (verified against tree-sitter-markdown v0.5.3's
        // node-types.json): markdown's opaque text-run leaf — a heading's
        // `heading_content` field resolves to one directly (atx) or via a
        // `paragraph` hop (setext, see resolve_name_leaf below). Its own
        // source text (byte range, taken as-is) IS the heading text; it's
        // never walked further, same "whole node text, no decomposition"
        // treatment `template_type` already gets.
        [[nodiscard]] bool is_name_leaf_kind(std::string_view kind)
        {
            return kind == "name" || // GDScript
                   kind == "identifier" || kind == "field_identifier" || kind == "destructor_name" ||
                   kind == "operator_name" || kind == "template_function" || kind == "template_method" ||
                   kind == "qualified_identifier" || kind == "template_type" ||
                   kind == "namespace_identifier" || kind == "nested_namespace_specifier" ||
                   kind == "type_identifier" || // C++, Rust, TypeScript/TSX
                   kind == "property_identifier" || kind == "private_property_identifier" || // TypeScript/TSX
                   kind == "generic_type" || kind == "scoped_type_identifier" || kind == "scoped_identifier" || // Rust
                   kind == "inline"; // Markdown
        }

        // Unwraps a C++ declarator chain (function_declarator /
        // pointer_declarator / reference_declarator / init_declarator) down
        // to its terminal name-bearing node. `reference_declarator` is a
        // special case: tree-sitter-cpp's node-types.json shows it has no
        // named "declarator" field (empty `fields{}`) — its wrapped
        // declarator is its one required *named child* instead, found via
        // `ts_node_named_child`, not `ts_node_child_by_field_name`.
        //
        // Three more special cases, all "a method-call receiver
        // chain wraps the real name behind ITS OWN field, not
        // 'declarator'" shapes, verified per grammar's node-types.json:
        //   - `field_expression` (C++ `obj.method`/`ptr->method`, Rust
        //     `obj.method` — both name the field "field", both resolve to
        //     `field_identifier`, already a leaf) — only the member name
        //     is extractable; the receiver's own type is unknown (a stated
        //     limitation, not a bug).
        //   - `member_expression` (TS/TSX `obj.method`) — same shape,
        //     field named "property" instead, resolving to
        //     `property_identifier`.
        //   - `generic_function` (Rust turbofish, `foo::<T>()`) — wraps
        //     its own callee behind a field ALSO named "function" (same
        //     name as call_expression's own field, convenient symmetry).
        //   - `paragraph` (markdown): a setext heading's
        //     `heading_content` field resolves to a `paragraph` node
        //     (verified against node-types.json — required, unlike atx's
        //     optional direct-to-`inline` field), and `paragraph` itself
        //     has NO field for its own `inline` child (positional, same
        //     shape as `reference_declarator`'s wrapped declarator) —
        //     hence sharing this branch rather than a field-based one.
        [[nodiscard]] TSNode resolve_name_leaf(TSNode node)
        {
            if (ts_node_is_null(node))
            {
                return node;
            }
            if (is_name_leaf_kind(ts_node_type(node)))
            {
                return node;
            }
            if (ts_node_type(node) == std::string_view{"reference_declarator"} ||
                ts_node_type(node) == std::string_view{"paragraph"})
            {
                if (ts_node_named_child_count(node) == 0)
                {
                    return TSNode{};
                }
                return resolve_name_leaf(ts_node_named_child(node, 0));
            }

            const TSNode declarator = ts_node_child_by_field_name(node, "declarator", sizeof("declarator") - 1);
            if (!ts_node_is_null(declarator))
            {
                return resolve_name_leaf(declarator);
            }

            const std::string_view kind = ts_node_type(node);
            const char* wrapped_field = kind == "field_expression" ? "field"
                : kind == "member_expression"                     ? "property"
                : kind == "generic_function"                      ? "function"
                // Java's
                // field_declaration/constant_declaration.declarator field
                // resolves to `variable_declarator`, NOT a bare identifier
                // the way C++'s equivalent does (verified against
                // node-types.json: variable_declarator's own required
                // "name" field is what actually holds the identifier,
                // "value"/"dimensions" are its other, unrelated fields).
                : kind == "variable_declarator"                   ? "name"
                                                                    : nullptr;
            if (wrapped_field != nullptr)
            {
                const TSNode wrapped = ts_node_child_by_field_name(node, wrapped_field, static_cast<std::uint32_t>(std::strlen(wrapped_field)));
                if (!ts_node_is_null(wrapped))
                {
                    return resolve_name_leaf(wrapped);
                }
            }
            return TSNode{};
        }

        // A `section`'s name is its heading's text, but
        // `section` has no field pointing at its heading (verified: the
        // grammar's own node-types.json gives `section` an empty `fields`
        // object — the heading is a plain, positional first-ish child).
        // Scans `node`'s own named children for the first `atx_heading` or
        // `setext_heading`, then resolves its `heading_content` FIELD down
        // to a leaf via `resolve_name_leaf` (atx: -> `inline` directly;
        // setext: -> `paragraph` -> `inline`, the new positional branch
        // added above). Returns an empty name — not an error — when no
        // heading child exists at all (a preamble section) or when a found
        // heading's `heading_content` is absent (atx's own field is
        // OPTIONAL: a bare "#" with nothing after it) — both are the same
        // "unnamed container" convention an anonymous namespace already
        // gets, not a special case needing extra handling downstream.
        [[nodiscard]] std::string resolve_section_name(TSNode section, std::string_view source)
        {
            const std::uint32_t count = ts_node_named_child_count(section);
            for (std::uint32_t i = 0; i < count; ++i)
            {
                const TSNode child = ts_node_named_child(section, i);
                const std::string_view kind = ts_node_type(child);
                if (kind != "atx_heading" && kind != "setext_heading")
                {
                    continue;
                }
                const TSNode heading_content = ts_node_child_by_field_name(
                    child, "heading_content", sizeof("heading_content") - 1);
                const TSNode leaf = resolve_name_leaf(heading_content);
                if (ts_node_is_null(leaf))
                {
                    return {};
                }
                const std::uint32_t start = ts_node_start_byte(leaf);
                const std::uint32_t end = ts_node_end_byte(leaf);
                return std::string(source.substr(start, end - start));
            }
            return {};
        }

        // Every child of `node` (named or not; a field can
        // tag either) tagged with `field_name`, in source order. Unlike
        // `ts_node_child_by_field_name` (tree-sitter's own first-match-only
        // primitive), this finds ALL of them — needed because some fields
        // are `"multiple": true` in the grammar (C++/Java's
        // `field_declaration.declarator`: "int a, b, c;" tags three sibling
        // declarators with the same field name).
        [[nodiscard]] std::vector<TSNode> field_children(TSNode node, std::string_view field_name)
        {
            std::vector<TSNode> result;
            const std::uint32_t count = ts_node_child_count(node);
            for (std::uint32_t i = 0; i < count; ++i)
            {
                const char* name = ts_node_field_name_for_child(node, i);
                if (name != nullptr && field_name == std::string_view{name})
                {
                    result.push_back(ts_node_child(node, i));
                }
            }
            return result;
        }

        // Extracts every name `node` yields — almost always exactly one, but
        // a node whose matched `name_fields` entry is multi-valued (see
        // `field_children` above) yields one per sibling declarator, so a
        // single `field_declaration`/`declaration` node fans out into one
        // name per variable instead of silently keeping only the first
        // (the same latent gap in both C++ and Java, since
        // both grammars mark `declarator` `"multiple": true`). Falls back to
        // a single empty-string entry when no `name_fields` entry matches at
        // all, preserving "no name concept" symbols (a comment, an
        // access_specifier, an anonymous namespace/extern "C" block) as
        // exactly one unnamed symbol, same as before.
        //
        // Tries each field in `name_fields` in order (was
        // a hardcoded "name" then "declarator" chain; now per-language data,
        // since Rust's `impl_item` names itself via neither — see
        // LanguageSpec::name_fields). GDScript's `constructor_definition`
        // (`func _init`) is the one documented quirk with no name-bearing
        // field at all — the grammar names it implicitly, so Kaarne does too
        // (see the GDScript Support plan's "quirk to handle explicitly");
        // this is a synthesized VALUE, not a field lookup, so it stays its
        // own hardcoded special case rather than folding into `name_fields`.
        [[nodiscard]] std::vector<std::string> extract_names(TSNode node, std::string_view source, std::span<const std::string_view> name_fields)
        {
            if (ts_node_type(node) == std::string_view{"constructor_definition"})
            {
                return {"_init"};
            }

            // Markdown `section`s can't be expressed via
            // `name_fields` at all (no field points at the heading), the
            // same "kind-specific, not field-driven" shape
            // constructor_definition already needed above. See
            // resolve_section_name's own comment for the full unwrap.
            if (ts_node_type(node) == std::string_view{"section"})
            {
                return {resolve_section_name(node, source)};
            }

            for (const auto& field : name_fields)
            {
                const std::vector<TSNode> matches = field_children(node, field);
                if (matches.empty())
                {
                    continue;
                }
                std::vector<std::string> names;
                names.reserve(matches.size());
                for (const TSNode match : matches)
                {
                    const TSNode leaf = resolve_name_leaf(match);
                    if (ts_node_is_null(leaf))
                    {
                        continue;
                    }
                    const std::uint32_t start = ts_node_start_byte(leaf);
                    const std::uint32_t end = ts_node_end_byte(leaf);
                    names.emplace_back(source.substr(start, end - start));
                }
                if (!names.empty())
                {
                    return names;
                }
            }
            return {std::string{}};
        }

        // Single-name convenience wrapper for callers that can't fan out
        // (parse_symbols' GDScript `class_name_statement` lookup — never a
        // multi-valued field).
        [[nodiscard]] std::string extract_name(TSNode node, std::string_view source, std::span<const std::string_view> name_fields)
        {
            return extract_names(node, source, name_fields).front();
        }

        [[nodiscard]] Symbol node_to_symbol(TSNode node, std::string_view source)
        {
            const TSPoint start = ts_node_start_point(node);
            const TSPoint end = ts_node_end_point(node);
            const std::uint32_t start_byte = ts_node_start_byte(node);
            const std::uint32_t end_byte = ts_node_end_byte(node);

            return Symbol{
                .kind = ts_node_type(node),
                .start_line = start.row + 1, // tree-sitter rows are 0-based
                .end_line = end.row + 1,
                .start_byte = start_byte,
                .end_byte = end_byte,
                .text = std::string(source.substr(start_byte, end_byte - start_byte)), // owning copy: `source` may not outlive this Symbol
            };
        }

        [[nodiscard]] bool contains_kind(std::span<const std::string_view> kinds, std::string_view kind)
        {
            return std::ranges::find(kinds, kind) != kinds.end();
        }

        // The first of `node`'s named children whose kind is in
        // `child_kinds`, text taken verbatim (no leaf-unwrap: the grammar
        // already gives a terminal identifier/scoped_identifier here).
        // Shared by `package_declaration` (below) and `import_declaration`
        // extraction — both have NO fields at all (verified
        // against node-types.json), so a field-based lookup like
        // `name_fields` doesn't apply.
        [[nodiscard]] std::optional<std::string> find_first_named_child_text(TSNode node, std::string_view source, std::span<const std::string_view> child_kinds)
        {
            const std::uint32_t count = ts_node_named_child_count(node);
            for (std::uint32_t i = 0; i < count; ++i)
            {
                const TSNode child = ts_node_named_child(node, i);
                if (contains_kind(child_kinds, ts_node_type(child)))
                {
                    const std::uint32_t start = ts_node_start_byte(child);
                    const std::uint32_t end = ts_node_end_byte(child);
                    return std::string(source.substr(start, end - start));
                }
            }
            return std::nullopt;
        }

        // Walks every descendant of `node` (a callable
        // symbol's `body`) looking for call-expression nodes, per this
        // language's `call_kinds`. Unconditional full descent, not the
        // controlled container/body recursion `collect_symbols` uses above
        // it: a call's own arguments can contain nested calls
        // (`foo(bar())`), and a locally-defined nested function (legal in
        // Rust/GDScript/TS, not in C++) has no symbol of its own today —
        // deliberately out of this doc's scope — so its calls are honestly
        // attributed to the enclosing callable rather than silently
        // dropped or requiring a whole nested-symbol mechanism this pass
        // doesn't build.
        //
        // A call node matching `call_kinds` is still visited for its own
        // nested calls afterward (the recursion doesn't stop at a match) —
        // `foo(bar())` must record both `foo` and `bar`.
        void collect_calls(TSNode node, std::string_view source, std::vector<CallSite>& out, const LanguageSpec& spec)
        {
            const std::string_view kind = ts_node_type(node);
            for (const auto& call_kind : spec.call_kinds)
            {
                if (kind != call_kind.kind)
                {
                    continue;
                }
                const TSNode callee = call_kind.callee_field.empty()
                    ? (ts_node_named_child_count(node) > 0 ? ts_node_named_child(node, 0) : TSNode{})
                    : ts_node_child_by_field_name(node, call_kind.callee_field.data(), static_cast<std::uint32_t>(call_kind.callee_field.size()));
                const TSNode leaf = resolve_name_leaf(callee);
                if (!ts_node_is_null(leaf))
                {
                    const std::uint32_t leaf_start = ts_node_start_byte(leaf);
                    const std::uint32_t leaf_end = ts_node_end_byte(leaf);
                    CallSite site{
                        .callee_text = std::string(source.substr(leaf_start, leaf_end - leaf_start)),
                        .start_byte = ts_node_start_byte(node),
                        .end_byte = ts_node_end_byte(node),
                    };

                    // A call whose leaf callee name is
                    // in include_call_names (GDScript's preload()/load())
                    // is ALSO an include, when it has exactly one
                    // string-literal argument. Checked here, not as a
                    // separate walk, because the call node is already in
                    // hand — `node`'s own `arguments` field (verified:
                    // GDScript's `call` has one, a single `arguments`
                    // node wrapping positional expression children).
                    if (contains_kind(spec.include_call_names, site.callee_text))
                    {
                        const TSNode arguments = ts_node_child_by_field_name(node, "arguments", sizeof("arguments") - 1);
                        if (!ts_node_is_null(arguments) && ts_node_named_child_count(arguments) == 1)
                        {
                            const TSNode arg = ts_node_named_child(arguments, 0);
                            if (ts_node_type(arg) == std::string_view{"string"})
                            {
                                const std::uint32_t arg_start = ts_node_start_byte(arg);
                                const std::uint32_t arg_end = ts_node_end_byte(arg);
                                site.include_target = std::string(source.substr(arg_start, arg_end - arg_start));
                            }
                        }
                    }
                    out.push_back(std::move(site));
                }
                break; // a node matches at most one call_kind entry
            }

            const std::uint32_t count = ts_node_named_child_count(node);
            for (std::uint32_t i = 0; i < count; ++i)
            {
                collect_calls(ts_node_named_child(node, i), source, out, spec);
            }
        }

        // `symbol`'s qualified_name: its own name prefixed with its parent's
        // qualified_name (already computed — parents are always inserted
        // into `out` before their children, see collect_symbols below), or
        // just its own name if there's no parent or the parent is unnamed
        // (an unnamed parent's own qualified_name is already its *inherited*
        // prefix, per this same rule applied one level up — so an anonymous
        // namespace/extern "C" block never breaks the chain for what's
        // nested inside it). `separator` is per-language
        // (was a hardcoded "::"; TypeScript/GDScript users type "Foo.bar").
        [[nodiscard]] std::string compute_qualified_name(
            const Symbol& symbol,
            std::optional<std::size_t> parent_index,
            const std::vector<Symbol>& out,
            std::string_view separator)
        {
            const std::string parent_prefix = parent_index ? out[*parent_index].qualified_name : std::string{};

            if (symbol.name.empty())
            {
                return parent_prefix;
            }
            return parent_prefix.empty() ? symbol.name : parent_prefix + std::string(separator) + symbol.name;
        }

        // Records `node` itself (linked back to `parent_index`), then — if
        // it's one of this language's container kinds — recurses into its
        // `body` field with this node's own index as the new parent_index. A
        // container and its members both end up in `out`, and recursion
        // naturally handles nested namespaces/classes for free (a nested
        // class's members point back to it, which points back to the outer
        // namespace, and so on). Deliberately driven by an explicit per-
        // language kind list rather than "recurse into anything with a
        // `body` field" — `function_definition` also has a `body` field
        // (its compound_statement), and function locals aren't symbols.
        //
        // Before any of that, a TRANSPARENT node (see
        // LanguageSpec::transparent_kinds) is skipped entirely: no Symbol
        // recorded, no noise row, no unnamed-symbol byte-position hashing —
        // its named children are visited directly with the CURRENT
        // parent_index, as if the wrapper weren't in the tree. This is
        // deliberately checked ahead of, and separately from, the
        // container/body machinery below: a transparent wrapper has no
        // `body` field to speak of (`export_statement`'s payload sits
        // behind `declaration`; `lexical_declaration` has no field at all),
        // and a transparent kind can itself wrap another transparent kind
        // (`export const foo = ...` is `export_statement` around
        // `lexical_declaration`) — recursing through this same function
        // unwraps arbitrarily deep chains for free, one layer per call.
        //
        // Storing `this_index` before recursing and reusing it afterward is
        // safe even though `out` keeps growing: std::vector indices stay
        // valid across reallocation, unlike pointers/references/iterators
        // into the vector would be.
        void collect_symbols(
            TSNode node,
            std::string_view source,
            std::vector<Symbol>& out,
            std::optional<std::size_t> parent_index,
            const LanguageSpec& spec)
        {
            if (contains_kind(spec.transparent_kinds, ts_node_type(node)))
            {
                const std::uint32_t count = ts_node_named_child_count(node);
                for (std::uint32_t i = 0; i < count; ++i)
                {
                    collect_symbols(ts_node_named_child(node, i), source, out, parent_index, spec);
                }
                return;
            }

            // C++ `template_declaration` transparency.
            // `template <typename T> T foo(...) {...}` (also a template
            // class/struct, and a nested `template_declaration` for an
            // out-of-line template member of a template class, e.g.
            // `template<class T> template<class U> void Foo<T>::bar(U)`)
            // wraps its real declaration (function_definition/
            // class_specifier/struct_specifier/alias_declaration/etc, found
            // as an ordinary positional named child — verified against
            // tree-sitter-cpp's node-types.json) behind a NON-body-shaped
            // node, so neither the generic transparent_kinds table (which
            // would need a `body` recursion this node doesn't have — it's
            // handled explicitly here instead) nor container_kinds ever
            // reached it: every templated declaration would be
            // invisible, contributing nothing but an unnamed noise row.
            //
            // Unlike a purely-syntactic wrapper (TypeScript's
            // export_statement, whose "export" keyword IS silently dropped
            // by the generic transparent_kinds path above), the template
            // parameter list is real signature-bearing text a caller wants
            // to see — the same treatment `constexpr`/`virtual` already get
            // for free, just for a modifier positioned in front of the
            // wrapped node rather than inside it. So: recurse into every
            // child except the `template_parameter_list` itself (found via
            // its own `parameters` field, not iterated as a "declaration"),
            // using the SAME parent_index (transparent to containment, same
            // as any other wrapper) — then, once that recursion has pushed
            // whatever real Symbol(s) it produced, walk back over exactly
            // the entries it added whose parent_index is this same value
            // (the wrapped declaration's own name(s) — a container's
            // members, added by the SAME recursive call, get a *different*
            // parent_index: the container's own new index — so they're
            // correctly left untouched) and re-point their start extent at
            // THIS node's own start, splicing "template <...>" back onto
            // the front of their `text` (and therefore Storage's
            // strip_body-derived `signature`), exactly as if it had been
            // part of the same node all along. Re-running this per level
            // for a nested template_declaration naturally widens the
            // extent out to the OUTERMOST "template <...>" line, since each
            // level unconditionally overwrites with its own (always
            // earlier) start.
            if (ts_node_type(node) == std::string_view{"template_declaration"})
            {
                const std::size_t before = out.size();
                const std::uint32_t count = ts_node_named_child_count(node);
                for (std::uint32_t i = 0; i < count; ++i)
                {
                    const TSNode child = ts_node_named_child(node, i);
                    if (ts_node_type(child) == std::string_view{"template_parameter_list"})
                    {
                        continue;
                    }
                    collect_symbols(child, source, out, parent_index, spec);
                }

                const std::uint32_t node_start_byte = ts_node_start_byte(node);
                const std::uint32_t node_start_line = ts_node_start_point(node).row + 1;
                for (std::size_t i = before; i < out.size(); ++i)
                {
                    if (out[i].parent_index != parent_index)
                    {
                        continue;
                    }
                    out[i].start_byte = node_start_byte;
                    out[i].start_line = node_start_line;
                    out[i].text = std::string(source.substr(node_start_byte, out[i].end_byte - node_start_byte));
                }
                return;
            }

            // A callable_kinds symbol's own `body` field
            // is walked for call sites right here, using the SAME TSNode
            // `node` this stack frame already has — no second parse, per
            // the doc's own headline. Deliberately separate from the
            // container/body machinery just below: a function's `body` is
            // scanned for CALLS, never recursed into for MORE SYMBOLS
            // (function locals still aren't symbols — that rule is
            // unchanged). Computed once per NODE (not per fan-out name)
            // since calls/include_target/base_names describe
            // the whole declaration, not any one of its names — a fan-out
            // node is never itself callable/include/inherits-bearing in any
            // current LanguageSpec, but sharing the computation rather than
            // hardcoding that assumption keeps the two concerns decoupled.
            std::vector<CallSite> calls;
            if (contains_kind(spec.callable_kinds, ts_node_type(node)))
            {
                const TSNode body = ts_node_child_by_field_name(node, "body", sizeof("body") - 1);
                if (!ts_node_is_null(body))
                {
                    collect_calls(body, source, calls, spec);
                }
            }

            // An include_kinds match (C++'s
            // preproc_include) takes its target field's text VERBATIM, no
            // resolve_name_leaf unwrap: the field is already a terminal
            // string_literal/system_lib_string, not a name needing
            // decomposition, and the delimiters ("Foo.hpp" vs <vector>)
            // are meaningful, kept as-is rather than stripped here (see
            // Symbol::include_target's own comment for why).
            std::optional<std::string> include_target;
            for (const auto& include_kind : spec.include_kinds)
            {
                if (ts_node_type(node) != include_kind.kind)
                {
                    continue;
                }
                const TSNode target = ts_node_child_by_field_name(
                    node, include_kind.callee_field.data(), static_cast<std::uint32_t>(include_kind.callee_field.size()));
                if (!ts_node_is_null(target))
                {
                    const std::uint32_t start = ts_node_start_byte(target);
                    const std::uint32_t end = ts_node_end_byte(target);
                    include_target = std::string(source.substr(start, end - start));
                }
                break;
            }

            // An inherits_kinds match (C++'s
            // base_class_clause) is a plain CHILD of this container node,
            // not a field (verified: the grammar gives it none — see
            // LanguageSpec::InheritsSpec's own comment), so it has to be
            // found by scanning this node's own named children rather than
            // ts_node_child_by_field_name. Once found, every one of ITS
            // named children matching base_name_kinds is one base class —
            // multiple inheritance means multiple matches, all collected,
            // access_specifier/attribute_declaration siblings filtered out
            // by the kind check. Text taken verbatim, same "no leaf-unwrap"
            // reasoning as include_target.
            //
            // Every entry in `inherits_kinds` is tried
            // (no early exit once one matches), since Java's class_declaration
            // can carry BOTH a superclass entry AND an interfaces entry at
            // once (`class Foo extends Bar implements A, B`) — stopping at
            // the first match would silently drop whichever came second.
            // Entries that find nothing on this node (e.g. the superclass
            // entry tried against an enum_declaration, which has no such
            // field) simply contribute nothing, same as before.
            std::vector<std::string> base_names;
            for (const auto& inherits_kind : spec.inherits_kinds)
            {
                TSNode clause{};
                bool found_clause = false;
                if (!inherits_kind.field_name.empty())
                {
                    clause = ts_node_child_by_field_name(
                        node, inherits_kind.field_name.data(), static_cast<std::uint32_t>(inherits_kind.field_name.size()));
                    found_clause = !ts_node_is_null(clause);
                }
                else
                {
                    const std::uint32_t child_count = ts_node_named_child_count(node);
                    for (std::uint32_t i = 0; i < child_count; ++i)
                    {
                        const TSNode child = ts_node_named_child(node, i);
                        if (ts_node_type(child) == inherits_kind.clause_kind)
                        {
                            clause = child;
                            found_clause = true;
                            break;
                        }
                    }
                }
                if (!found_clause)
                {
                    continue;
                }

                if (!inherits_kind.unwrap_kind.empty())
                {
                    const std::uint32_t wrapper_count = ts_node_named_child_count(clause);
                    TSNode unwrapped{};
                    bool found_unwrapped = false;
                    for (std::uint32_t i = 0; i < wrapper_count; ++i)
                    {
                        const TSNode child = ts_node_named_child(clause, i);
                        if (ts_node_type(child) == inherits_kind.unwrap_kind)
                        {
                            unwrapped = child;
                            found_unwrapped = true;
                            break;
                        }
                    }
                    if (!found_unwrapped)
                    {
                        continue;
                    }
                    clause = unwrapped;
                }

                const std::uint32_t base_count = ts_node_named_child_count(clause);
                for (std::uint32_t i = 0; i < base_count; ++i)
                {
                    const TSNode base = ts_node_named_child(clause, i);
                    if (!contains_kind(inherits_kind.base_name_kinds, ts_node_type(base)))
                    {
                        continue;
                    }
                    const std::uint32_t start = ts_node_start_byte(base);
                    const std::uint32_t end = ts_node_end_byte(base);
                    base_names.push_back(std::string(source.substr(start, end - start)));
                }
            }

            std::size_t this_index = 0;
            for (const auto& name : extract_names(node, source, spec.name_fields))
            {
                Symbol symbol = node_to_symbol(node, source);
                symbol.name = name;
                symbol.parent_index = parent_index;
                symbol.qualified_name = compute_qualified_name(symbol, parent_index, out, spec.qualified_name_separator);
                symbol.calls = calls;
                symbol.include_target = include_target;
                symbol.base_names = base_names;

                out.push_back(std::move(symbol));
                this_index = out.size() - 1;
            }

            if (!contains_kind(spec.container_kinds, ts_node_type(node)))
            {
                return;
            }

            // A positional container (markdown's
            // `section`) has no `body` FIELD at all: its members are its own
            // named children directly (nested sections, paragraphs, fenced
            // code blocks, ...). The heading child itself gets visited too
            // (it isn't a container/indexable kind, so it falls through
            // extract_names' no-match fallback into one unnamed noise row) —
            // the same treatment C++'s `comment`/`access_specifier` siblings
            // already get inside an ordinary `declaration_list`, not a new
            // gap this mechanism introduces.
            if (contains_kind(spec.positional_container_kinds, ts_node_type(node)))
            {
                const std::uint32_t count = ts_node_named_child_count(node);
                for (std::uint32_t i = 0; i < count; ++i)
                {
                    collect_symbols(ts_node_named_child(node, i), source, out, this_index, spec);
                }
                return;
            }

            const TSNode body = ts_node_child_by_field_name(node, "body", sizeof("body") - 1);
            if (ts_node_is_null(body))
            {
                return;
            }

            if (contains_kind(spec.list_body_kinds, ts_node_type(body)))
            {
                const std::uint32_t count = ts_node_named_child_count(body);
                for (std::uint32_t i = 0; i < count; ++i)
                {
                    collect_symbols(ts_node_named_child(body, i), source, out, this_index, spec);
                }
            }
            else
            {
                // Not every container's `body` is a list — C++'s unbraced
                // `extern "C" void foo();` form has `body` be a single
                // declaration/function_definition directly. Recurse into it
                // as one child rather than iterating its own internal
                // children as if they were siblings.
                collect_symbols(body, source, out, this_index, spec);
            }
        }

        // GDScript-only — the file-implicit root's own top-level `extends`.
        // extends_statement is a plain positional child of `source` (the
        // grammar's root rule, verified: "fields": {} — no fields at all,
        // unlike class_definition's real `extends` field), so the generic
        // field-based LanguageSpec::InheritsSpec mechanism can't reach it —
        // that mechanism operates on a real container TSNode, and the
        // synthesized root Symbol (has_implicit_root_container's whole
        // point) has no class_definition-shaped node to query a field on.
        // Deliberately its own small, GDScript-specific scan rather than a
        // second inherits_kinds entry: a field-tagged child is STILL a
        // regular positional child too, so a positional entry tried
        // against every container node would also match class_definition's
        // OWN extends field a second time and double the base name. Same
        // two-hop unwrap as the field-based path (extends_statement's
        // positional child is a `type` node, which wraps the `identifier`
        // — verified against node-types.json); the string/get_node
        // extends forms contribute nothing here, same honest gap as the
        // field-based path takes for those.
        [[nodiscard]] std::optional<std::string> gdscript_root_extends_base_name(TSNode root, std::string_view source)
        {
            const std::uint32_t count = ts_node_named_child_count(root);
            for (std::uint32_t i = 0; i < count; ++i)
            {
                const TSNode child = ts_node_named_child(root, i);
                if (ts_node_type(child) != std::string_view{"extends_statement"})
                {
                    continue;
                }
                const std::uint32_t inner_count = ts_node_named_child_count(child);
                for (std::uint32_t j = 0; j < inner_count; ++j)
                {
                    const TSNode type_node = ts_node_named_child(child, j);
                    if (ts_node_type(type_node) != std::string_view{"type"})
                    {
                        continue;
                    }
                    const std::uint32_t type_child_count = ts_node_named_child_count(type_node);
                    for (std::uint32_t k = 0; k < type_child_count; ++k)
                    {
                        const TSNode id_node = ts_node_named_child(type_node, k);
                        if (ts_node_type(id_node) == std::string_view{"identifier"})
                        {
                            const std::uint32_t start = ts_node_start_byte(id_node);
                            const std::uint32_t end = ts_node_end_byte(id_node);
                            return std::string(source.substr(start, end - start));
                        }
                    }
                }
                break; // at most one top-level extends_statement
            }
            return std::nullopt;
        }
    } // namespace

    std::expected<Parser, Error> Parser::create(const LanguageSpec& spec)
    {
        TSParser* parser = ts_parser_new();
        if (parser == nullptr)
        {
            return std::unexpected(Error{.code = 1, .message = "tree-sitter: ts_parser_new returned null"});
        }

        if (!ts_parser_set_language(parser, spec.language))
        {
            ts_parser_delete(parser);
            return std::unexpected(Error{.code = 2, .message = "tree-sitter: language version incompatible with this parser"});
        }

        return Parser(parser, spec);
    }

    Parser::Parser(TSParser* parser, LanguageSpec spec)
        : parser_(parser), spec_(spec)
    {
    }

    Parser::~Parser()
    {
        if (parser_ != nullptr)
        {
            ts_parser_delete(parser_);
        }
    }

    Parser::Parser(Parser&& other) noexcept
        : parser_(std::exchange(other.parser_, nullptr)),
          spec_(other.spec_)
    {
    }

    Parser& Parser::operator=(Parser&& other) noexcept
    {
        if (this != &other)
        {
            if (parser_ != nullptr)
            {
                ts_parser_delete(parser_);
            }
            parser_ = std::exchange(other.parser_, nullptr);
            spec_ = other.spec_;
        }
        return *this;
    }

    std::expected<ParseResult, Error> Parser::parse_symbols(std::string_view source) const
    {
        TSTree* tree = ts_parser_parse_string(
            parser_,
            nullptr,
            source.data(),
            static_cast<std::uint32_t>(source.size()));

        if (tree == nullptr)
        {
            return std::unexpected(Error{.code = 3, .message = "tree-sitter: parse returned null tree"});
        }

        const TSNode root = ts_tree_root_node(tree);
        const bool has_error = ts_node_has_error(root);

        std::vector<Symbol> symbols;

        // GDScript: the file itself is the implicit top-level class (no real
        // tree-sitter node for it — see Languages::gdscript()'s
        // has_implicit_root_container). Synthesize one Kaarne-only Symbol so
        // every top-level member gets a real parent_index instead of
        // nullopt. Named from a top-level `class_name_statement` when
        // present (152/401 real files have one, per the GDScript Support
        // plan's research); empty otherwise — a stable identity from the
        // file's own path is a storage-layer concern (SymbolStore knows the
        // path; Parser only ever sees source text).
        std::optional<std::size_t> root_parent_index;
        if (spec_.has_implicit_root_container)
        {
            Symbol file_symbol = node_to_symbol(root, source);
            file_symbol.kind = "gdscript_file"; // Kaarne's own synthesized kind, not a real tree-sitter node type
            file_symbol.name.clear();

            const std::uint32_t count = ts_node_named_child_count(root);
            for (std::uint32_t i = 0; i < count; ++i)
            {
                const TSNode child = ts_node_named_child(root, i);
                if (ts_node_type(child) == std::string_view{"class_name_statement"})
                {
                    file_symbol.name = extract_name(child, source, spec_.name_fields);
                    break;
                }
            }

            // The script's own top-level `extends`
            // (e.g. `extends Node2D`), the overwhelmingly common real-
            // world GDScript pattern — see gdscript_root_extends_base_name's
            // own comment for why this can't go through the generic
            // inherits_kinds mechanism the same way class_definition does.
            if (auto base = gdscript_root_extends_base_name(root, source))
            {
                file_symbol.base_names.push_back(*base);
            }

            file_symbol.qualified_name = file_symbol.name;
            symbols.push_back(std::move(file_symbol));
            root_parent_index = 0;
        }

        const std::uint32_t count = ts_node_named_child_count(root);
        for (std::uint32_t i = 0; i < count; ++i)
        {
            collect_symbols(ts_node_named_child(root, i), source, symbols, root_parent_index, spec_);
        }

        // See LanguageSpec::package_kind's own comment. Java's
        // `package_declaration` names the file's package; every symbol's
        // `qualified_name` gets it prepended (`Foo` -> `com.foo.Foo`) so it
        // matches how imports spell a fully-qualified target. A simple
        // string prepend on every symbol works uniformly regardless of
        // nesting depth: `compute_qualified_name` already built the whole
        // unprefixed ancestor chain above, before this pass runs. Skipped
        // for an unnamed symbol (empty qualified_name) — same "no name, no
        // identity" invariant `compute_qualified_name` itself applies.
        if (!spec_.package_kind.empty())
        {
            static constexpr std::string_view kPackageNameChildKinds[] = {"scoped_identifier", "identifier"};
            const std::uint32_t root_count = ts_node_named_child_count(root);
            for (std::uint32_t i = 0; i < root_count; ++i)
            {
                const TSNode child = ts_node_named_child(root, i);
                if (ts_node_type(child) != spec_.package_kind)
                {
                    continue;
                }
                const std::optional<std::string> package_name = find_first_named_child_text(child, source, kPackageNameChildKinds);
                if (package_name && !package_name->empty())
                {
                    for (Symbol& symbol : symbols)
                    {
                        if (!symbol.qualified_name.empty())
                        {
                            symbol.qualified_name = *package_name + std::string(spec_.qualified_name_separator) + symbol.qualified_name;
                        }
                    }
                }
                break;
            }
        }

        // import_declaration is file-scoped, never
        // nested, so it's collected the same way as the package name just
        // above: one scan of root's own children, not through
        // collect_symbols' recursive walk. Attached to every TOP-LEVEL
        // container symbol (parent_index == nullopt) once collected — a
        // compilation unit's imports belong to whatever types it declares
        // (LanguageSpec::ImportSpec's own comment). A wildcard import (an
        // `asterisk` sibling present) is parked, contributing nothing.
        if (!spec_.import_kinds.empty())
        {
            std::vector<std::string> import_targets;
            const std::uint32_t root_count = ts_node_named_child_count(root);
            for (std::uint32_t i = 0; i < root_count; ++i)
            {
                const TSNode child = ts_node_named_child(root, i);
                for (const auto& import_kind : spec_.import_kinds)
                {
                    if (ts_node_type(child) != import_kind.kind)
                    {
                        continue;
                    }
                    bool is_wildcard = false;
                    if (!import_kind.skip_if_child_kind.empty())
                    {
                        const std::uint32_t grandchild_count = ts_node_named_child_count(child);
                        for (std::uint32_t j = 0; j < grandchild_count; ++j)
                        {
                            if (ts_node_type(ts_node_named_child(child, j)) == import_kind.skip_if_child_kind)
                            {
                                is_wildcard = true;
                                break;
                            }
                        }
                    }
                    if (!is_wildcard)
                    {
                        if (auto target = find_first_named_child_text(child, source, import_kind.name_child_kinds))
                        {
                            import_targets.push_back(std::move(*target));
                        }
                    }
                    break;
                }
            }

            if (!import_targets.empty())
            {
                for (Symbol& symbol : symbols)
                {
                    if (!symbol.parent_index && contains_kind(spec_.container_kinds, symbol.kind))
                    {
                        symbol.import_targets = import_targets;
                    }
                }
            }
        }

        ts_tree_delete(tree);
        return ParseResult{.symbols = std::move(symbols), .has_error = has_error};
    }

    std::vector<HighlightToken> Parser::collect_highlight_tokens(std::string_view source) const
    {
        std::vector<HighlightToken> tokens;
        // No token data at all (markdown) — skip the parse entirely.
        if (spec_.comment_kinds.empty() && spec_.string_kinds.empty() && spec_.number_kinds.empty())
        {
            return tokens;
        }
        TSTree* tree = ts_parser_parse_string(parser_, nullptr, source.data(), static_cast<std::uint32_t>(source.size()));
        if (tree == nullptr)
        {
            return tokens; // decoration, not data — empty, never an error
        }

        const auto kind_in = [](std::span<const std::string_view> kinds, std::string_view kind) {
            for (const auto& candidate : kinds)
            {
                if (candidate == kind)
                {
                    return true;
                }
            }
            return false;
        };
        const auto emit = [&tokens](const TSNode& node, std::string_view cls) {
            const auto start = ts_node_start_byte(node);
            const auto end = ts_node_end_byte(node);
            if (end > start)
            {
                tokens.push_back(HighlightToken{.start_byte = start, .end_byte = end, .cls = cls});
            }
        };

        // Iterative DFS — comments nest arbitrarily deep and recursion
        // depth on a hostile file is not a crash worth having.
        std::vector<TSNode> stack{ts_tree_root_node(tree)};
        while (!stack.empty())
        {
            const TSNode node = stack.back();
            stack.pop_back();
            const std::string_view kind = ts_node_type(node);
            if (ts_node_is_named(node))
            {
                if (kind_in(spec_.comment_kinds, kind))
                {
                    emit(node, "com");
                    continue; // whole node is the token — no descent
                }
                if (kind_in(spec_.string_kinds, kind))
                {
                    emit(node, "str");
                    continue;
                }
                if (kind_in(spec_.number_kinds, kind))
                {
                    emit(node, "num");
                    continue;
                }
            }
            else
            {
                // Anonymous tokens classify by shape — the language-
                // agnostic trick: `if`/`return`/`fn` are alphabetic,
                // `{`/`->`/`;` are not.
                const bool alphabetic = !kind.empty() &&
                    (static_cast<bool>(std::isalpha(static_cast<unsigned char>(kind.front()))) || kind.front() == '_');
                emit(node, alphabetic ? "kw" : "punct");
                continue; // anonymous nodes are leaves for our purposes
            }
            const std::uint32_t child_count = ts_node_child_count(node);
            // Reverse push so tokens come out in source order without a
            // sort — the client paints spans positionally.
            for (std::uint32_t i = child_count; i > 0; --i)
            {
                stack.push_back(ts_node_child(node, i - 1));
            }
        }

        ts_tree_delete(tree);
        return tokens;
    }
} // namespace kaarne::Parsing
