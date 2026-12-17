// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The ONE place the daemon reads a path a request supplies. Registered by
// register_content_routes (ContentRoutes.cpp), one statement in
// Server::register_api_routes:
//
//   GET /api/content/roots                              the roots THIS caller may read
//   GET /api/content/file?path=<abs>&since=&maxBytes=   one file under a root
//   GET /api/content/dir?path=<abs>                     one folder's entries, no recursion
//   POST /api/content/resolve {from, targets}           where a note's links point (RESOLVE below)
//
// ROOTS (an allow-list, nothing else is ever read):
//   evidence   Orchestrator::build_root()/evidence            (Stale::is_evidence_path's root)
//   buildLogs  Orchestrator::build_root()/jobs                (every build job's <jobId>.log and its
//                                                             <jobId>-screenshots folder, ToolsBuild.cpp)
//   repos      the local_root of every repo in the caller's Storage::visible_repo_ids
//
// A PATH IS SERVED ONLY WHEN ALL OF THESE HOLD (locate_content_path, then the gate):
//   1. it is absolute, has no `..` component, no control character, is not a UNC / device path
//      and (Windows) carries no `:` after the drive letter (no alternate data stream);
//   2. its std::filesystem::weakly_canonical form lies under a root (Orchestrator::resolves_under)
//      or is the root itself; when several roots contain it, the deepest one decides;
//   3. no component below that root is a reparse point (Orchestrator::is_reparse_point: a junction
//      or symlink is refused even when it points back inside the root) or starts with `.`
//      (.git, .kaarne, .env: a repo checkout's own secrets never leave it through this route);
//   4. the root's gate admits the caller:
//        evidence   evidence_folder_readable: the first folder below the root is a
//                   task id and the caller is a member (Viewer or above) of that task's workspace;
//                   an instance admin passes; a folder that is not a task id, and the root itself,
//                   are admin only
//        buildLogs  any authenticated principal, as GET /api/build-jobs/:id/log
//        repos      the repo is in visible_repo_ids, and so is the deepest registered repo whose
//                   local_root contains the path (a repo nested in a visible one keeps its own gate)
//   5. (repos) git does not ignore it -- THE IGNORE FILTER below;
//   6. (/file) its extension is in the type table below.
// Everything else -- unknown, denied, outside every root, a reparse point, a malformed path, a
// directory asked as a file, a path git ignores -- is ONE 404 with identical bytes, so the route
// never says whether a path exists. A device token is not on the device allowlist and is refused
// before any of this.
//
// THE IGNORE FILTER (rule 5). A repo root serves a working tree, and a working tree holds what
// the repository deliberately leaves out: local configuration, credentials, build output. So for
// a repo root that lies in a git work tree (at the root or above it, a `.git` file or a `.git`
// directory holding `HEAD`, found on the filesystem as git's own discovery finds it; no git is
// started for any other root, and the evidence and build-log roots are never asked):
//   * ONE `git check-ignore --stdin -z` per request (Orchestrator::run_git_bounded_with_input:
//     argv, no shell, kContentIgnoreGitTimeoutMs, the child killed by its own handle past that),
//     run in the root, fed `./<path below the root>` NUL-separated -- for /dir the folder itself
//     and every entry it would list, in that one call. Nothing is cached across requests: the
//     ignore rules and the index change whenever someone edits a file.
//   * git's answer is git's: per-directory .gitignore files, .git/info/exclude and the user's
//     global excludes all count; a `!` pattern re-includes; a TRACKED file is never ignored,
//     whatever pattern matches it (it is repository content).
//   * an ignored path is the 404 above, and is left out of a listing; a file or folder below an
//     ignored folder is ignored. The question is put for EVERY admitted repo path, existing or
//     not (check-ignore matches patterns, not files), so a missing path and an ignored one cost
//     the same git call.
//   * FAIL CLOSED: git cannot be started, does not finish in time, exits with anything but 0 or
//     1, or names a path it was not asked about -> everything that request asked about is the
//     404 (never a 500), and one rate-limited `content-ignore` line goes to server.log. A path
//     inside a submodule is such a failure (check-ignore refuses to look into one).
//   * a root that is not the top of its work tree and is ITSELF ignored by it (a notes folder
//     the enclosing repository leaves out) is served as a non-git root: the enclosing repository
//     says nothing about what is inside, and filtering would leave the root with no content.
//
// /file  a text type answers JSON {since, next, size, text, done, mediaType} exactly like the
//        build-log route (Tools::read_build_log_range, at most 64 KiB per response, UTF-8 safe;
//        `maxBytes` narrows it, `done` = everything up to `size` was delivered); a binary type
//        answers its bytes whole up to kContentBinaryMaxBytes (25 MB), above that
//        413 `too_large` with `size` and `maxBytes`; an extension the table does not list is
//        415 `unsupported_type` with `size` (only ever said to a caller the gate admitted).
//        HTML is a text type: it is served as source, never as text/html.
// /dir   {entries: [{name, kind: "file"|"dir", bytes, modifiedAt}], truncated}, at most
//        kContentDirMaxEntries entries, sorted by name; reparse points, dot entries and (rule 5)
//        ignored entries are left out. Under the ignore filter at most kContentDirScanMaxEntries
//        entries are read from the folder before git is asked; a folder holding more answers
//        `truncated` true.
// Headers on every /file answer, as the attachment routes: X-Content-Type-Options: nosniff,
// Content-Security-Policy: sandbox; default-src 'none', Cache-Control: private, no-store
// (a file's bytes and a page's source never reach a browser's disk cache; the
// attachment routes answer the same), Content-Disposition inline for image / pdf / text and
// attachment for audio / video.
//
// VIEWS:
//
//   POST   /api/content/views {path, mode}   authed; `path` passes every rule of /file and is an html, htm or
//                                            xhtml file; `mode` is "balanced" or "interactive"
//                                            (anything else is 400 bad_request) -> {viewId, url, expiresAt, endsAt, mode}
//                                            (expiresAt: the idle deadline as of now; endsAt: the absolute end)
//   DELETE /api/content/views                authed; the id in the JSON body {viewId} or ?viewId= (never in the
//                                            path: request paths reach log lines) -> 204, or the 404 when the
//                                            caller has no such live view
//   GET    /content-view/<viewId>/<relative> NO Bearer: the id is the permission
//
// A view id is 256 random bits (64 hex), kept in memory only, bound to the principal that made it, the
// entry file's folder (canonical), the mode and the PEER CLASS of the POST:
// loopback or network, from the TCP peer address (ContentRouteHost::
// peer_address), never from a header. A view made from the network is also bound to that EXACT peer address:
// every other network peer is refused, so an id that leaks from a LAN / WireGuard
// client reads nothing from another machine. Peers behind one NAT share an address, and a client whose address changes
// loses the view and makes a new one. A GET from a peer of the other class, or from another network address, is the 404
// and neither restarts the idle clock nor drops the view. A peer whose address cannot be read is neither class
// (content_peer_class): it can make no view (403) and is served none (the 404). It expires after kContentViewIdleExpiry without a request, kContentViewAbsoluteLifetime
// after it was made (no request moves that), and when its owner DELETEs it; past kContentViewMaxPerPrincipal live
// views the owner's least recently used one is dropped. A daemon restart forgets every view. Residual: any local
// process that obtains the id reads the folder over loopback until the view ends.
// Every /content-view/ request re-reads the bound principal (gone or revoked: the 404; the admin flag as
// it is now) and re-runs rules 1-5 above AS THAT PRINCIPAL on <the view's folder>/<relative>; the result
// must lie in the view's folder or below. Its own type rows: the table above plus css, woff, woff2,
// ttf, otf, ico and xhtml, answered as raw bytes under their real media type (text types with
// charset=utf-8); js and mjs (text/javascript, no CORS allowance) only in an Interactive view, never in a
// Balanced one. An html / htm / xhtml answer additionally needs `Sec-Fetch-Dest: iframe`
// (a view opened directly in a tab is never a page). Only GET is served; every other method
// (and a GET carrying a body) is refused in the daemon's pre-routing hook before its body is read
// (content_view_refused_before_body below). EVERY refusal --
// unknown or expired id, a peer of the other class, wrong method, outside the folder, `..`, a dot folder, a reparse point, a git-ignored
// file, a file with more than one hard link (its other name may lie outside the folder; /api/content/file
// does not apply this rule), a type outside the rows, html without the frame header, over the byte cap -- is the content 404.
// Headers on EVERY /content-view/ answer, refusals included:
//   Content-Security-Policy: sandbox; default-src 'none'; form-action 'none'; base-uri 'none';
//     frame-ancestors 'self'; style-src <P> 'unsafe-inline'; img-src <P> data:; font-src <P>; media-src <P>
//   X-Content-Type-Options: nosniff, Referrer-Policy: no-referrer, Cache-Control: private, no-store,
//   X-DNS-Prefetch-Control: off; and Access-Control-Allow-Origin: * on a served font only (a font load is a
//   CORS load, and the sandboxed page's origin is opaque).
// <P> = <scheme>://<Host of this request>/content-view/<viewId>/ -- never 'self', which would match every
// other view id. The scheme is the one the view was made over (the POST's Origin, which the daemon's
// Origin check pins to http(s)://<Host>; http without one). A request whose id segment is not 64 hex or
// whose Host is not a plain host[:port] is the 404 under the same policy with no source at all.
// INTERACTIVE: a SERVED page
// (html / htm / xhtml, so frame-only) of a view made with mode "interactive" carries the Interactive policy
// instead, and nothing else does -- its other answers and every refusal keep the Balanced one above:
//   Content-Security-Policy: sandbox allow-scripts; default-src 'none'; form-action 'none'; base-uri 'none';
//     frame-ancestors 'self'; script-src <P> 'unsafe-inline'; style-src <P> 'unsafe-inline'; img-src <P> data:
//     blob:; font-src <P>; media-src <P>; connect-src 'none'; frame-src 'none'; child-src 'none';
//     worker-src 'none'; object-src 'none'; manifest-src 'none'
// The page runs with an opaque origin: it cannot read Kaarne or the token, but WebRTC and script-made
// preconnect / dns-prefetch still reach the outside in every engine measured ("may still signal out").
// The viewer frames it with <iframe sandbox="allow-scripts"> and never allow-same-origin.
// The view id never reaches server.log: the dispatch lock is taken under the fixed label
// "HTTP /content-view", and the /api routes never carry the id in their path.
//
// RESOLVE: where does a link in a vault note point?
//
//   POST /api/content/resolve {from: <absolute path of the document>, targets: ["Name", "dir/Name#x" ...]}   authed
//     -> {results: [{target, status: "found", path, via: "root"|"document"|"name"}
//                  |{target, status: "ambiguous", candidates: [path ...]}
//                  |{target, status: "none"}], walkTruncated}
//
// `from` is read as /file reads a path: every refusal of rules 1-6's gate (it is not a servable existing file of a served type,
// is outside the caller's roots, is git-ignored, ...) is the content 404, with the same bytes, for the whole request. A body that
// is not {from: string, targets: [at most kContentResolveMaxTargets strings]} is 400 bad_request. Each target is then tried in
// this order, the first step with a hit deciding it:
//   1. root      the path from the root of the repo `from` lies in
//   2. document  the path relative to the document's own folder (a `../` may climb; the result must still be admitted)
//   3. name      a file whose name (or trailing path) equals the target anywhere under that root, compared without regard
//                to letter case: ONE = found, several = ambiguous (the first kContentResolveMaxCandidates, sorted).
//                A bounded walk of the root (kContentResolveWalkMaxEntries entries, kContentResolveWalkMaxDepth deep; dot
//                entries and reparse points are not entered), cached per root for kContentResolveWalkTtl.
// A target with no extension of a served type is tried as `<target>.md` first, then as spelled (`[[Name]]` is a note,
// `[[pic.png]]` is the picture). Every candidate must pass what /file passes for it -- rules 1-5 and 3b, an existing regular
// file of a served type -- so a refused, ignored, hidden or missing file is `none`, which does not say which. `path` is spelled
// from the repo's stored root, as /api/content/roots gives it. A target with a control character or a `:`, empty, or over
// kContentResolveTargetMaxBytes is `none`. `walkTruncated` says the name step's walk was cut (a `none` may be a file the walk
// did not reach). Reads only: no write, no index change; at most one `git check-ignore` per step.
//
// Nothing here writes, executes, or stores anything. Locks: the handlers run inside
// register_api_routes' own `authed` wrapper (dispatch_mutex_ held) and do their Storage reads
// there; EVERY filesystem call runs inside ContentRouteHost::slow_io, which is
// Server::unlock_dispatch_for_slow_io.

#include "kaarne/Error.hpp"
#include "kaarne/Mcp/RouteTable.hpp" // RouteRecorder, register_content_routes' parameter
#include "kaarne/Storage/Database.hpp"
#include "kaarne/Storage/PrincipalStore.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The include policy of Server.hpp: no header includes <httplib.h>.
namespace httplib
{
    struct Request;
    struct Response;
    class Server;
} // namespace httplib

namespace kaarne::Mcp
{
    // ---- the type table ---------------------------------------------------------------------
    // ONE table for what Kaarne serves under a real media type: the attachment routes read it
    // through safe_attachment_content_type, the content routes through content_type_for_path.

    enum class ContentKind
    {
        Text,   // answered as ranged JSON text
        Binary, // answered whole, under the byte cap
    };

    struct ContentType
    {
        std::string_view extension;  // lower case, no dot
        std::string_view media_type; // lower case, no parameters
        ContentKind kind;
        bool inline_ok;       // Content-Disposition: inline (image, pdf, text); else attachment
        bool attachment_safe; // an attachment whose poster claims this media type is served under it
    };

    // The row for a file extension ("png", ".PNG"); nullptr = not a type Kaarne serves.
    [[nodiscard]] const ContentType* content_type_for_extension(std::string_view extension);
    [[nodiscard]] const ContentType* content_type_for_path(const std::filesystem::path& path);

    // The Content-Type a stored attachment is served under. The media type is whatever the
    // poster claimed, so only the table's `attachment_safe` types (which cannot run script in
    // the dashboard origin) are echoed; everything else (html, svg, xml, ...) is opaque bytes.
    [[nodiscard]] std::string safe_attachment_content_type(std::string_view media_type);

    // Content-Disposition: an ASCII fallback filename plus the RFC 5987 UTF-8 form.
    [[nodiscard]] std::string attachment_disposition(std::string_view name, bool inline_ok);

    // ---- limits -----------------------------------------------------------------------------
    inline constexpr std::uint64_t kContentBinaryMaxBytes = 25ULL * 1024 * 1024;
    inline constexpr std::size_t kContentDirMaxEntries = 2000;
    // Rule 5: how many entries of one folder are read (and put to git in one call) before the
    // ignored ones are dropped and the listing is cut to kContentDirMaxEntries.
    inline constexpr std::size_t kContentDirScanMaxEntries = 4 * kContentDirMaxEntries;
    // Rule 5: the bound on the one `git check-ignore` call of a request; past it the answer is the 404.
    inline constexpr int kContentIgnoreGitTimeoutMs = 10000;
    // The smallest text range: a cut may hold back up to 3 bytes of a split UTF-8 sequence,
    // so 4 always makes progress.
    inline constexpr std::size_t kContentTextMinBytes = 4;
    inline constexpr std::size_t kContentPathMaxBytes = 4096;

    // POST /api/content/resolve: its bounds.
    inline constexpr std::size_t kContentResolveMaxTargets = 64;
    inline constexpr std::size_t kContentResolveTargetMaxBytes = 512;
    inline constexpr std::size_t kContentResolveMaxCandidates = 8; // listed in an ambiguous answer
    inline constexpr std::size_t kContentResolveMaxExamined = 32;  // name matches looked at per variant
    inline constexpr std::size_t kContentResolveWalkMaxEntries = 50000;
    inline constexpr int kContentResolveWalkMaxDepth = 24;
    inline constexpr std::size_t kContentResolveWalkCacheRoots = 8;
    inline constexpr std::chrono::seconds kContentResolveWalkTtl{10};

    // ---- roots and containment --------------------------------------------------------------
    enum class ContentRootKind
    {
        Evidence,
        BuildLogs,
        Repo,
    };

    struct ContentRoot
    {
        ContentRootKind kind = ContentRootKind::Repo;
        std::filesystem::path path;
        std::int64_t repo_id = 0;  // Repo only
        std::string stored_root;   // Repo only: repo.local_root as stored
    };

    [[nodiscard]] std::filesystem::path content_evidence_root();
    [[nodiscard]] std::filesystem::path content_build_log_root();

    struct ContentLocation
    {
        ContentRootKind kind = ContentRootKind::Repo;
        std::int64_t repo_id = 0;
        std::string stored_root;
        std::filesystem::path root;     // the root's weakly_canonical form (rule 5 runs git there)
        std::filesystem::path resolved; // weakly_canonical; the only path that is ever opened
        std::string relative;           // below the root, '/' separated; "" = the root itself
        std::string first_segment;      // the first component of `relative`; "" for the root
    };

    // Rules 1-3 of the header comment. Filesystem only (never call it under dispatch_mutex_);
    // nullopt = not servable, for whatever reason. The path need not exist.
    [[nodiscard]] std::optional<ContentLocation> locate_content_path(std::string_view raw_path, const std::vector<ContentRoot>& roots);

    // The one predicate: may `principal` read the evidence folder `folder` (the
    // first path segment below the evidence root; "" = the root itself)?
    [[nodiscard]] std::expected<bool, Error> evidence_folder_readable(
        Storage::Database& db, const Storage::AuthenticatedPrincipal& principal, std::string_view folder);

    // ---- registration -----------------------------------------------------------------------
    using ContentRouteHandler = std::function<void(const Storage::AuthenticatedPrincipal&, const httplib::Request&, httplib::Response&)>;
    using ContentHttpHandler = std::function<void(const httplib::Request&, httplib::Response&)>;

    // What the routes need from the Server that registers them.
    struct ContentRouteHost
    {
        // register_api_routes' own `authed`: dispatch_mutex_ for the handler, bearer auth, the device allowlist.
        std::function<ContentHttpHandler(ContentRouteHandler)> authed;
        // Server::db(); only called with dispatch_mutex_ held (inside an `authed` handler, outside slow_io).
        std::function<Storage::Database&()> db;
        // Runs `io` with dispatch_mutex_ released (Server::unlock_dispatch_for_slow_io) and re-taken after.
        std::function<void(const std::function<void()>& io)> slow_io;
        // dispatch_mutex_ for the handler under the FIXED label "HTTP /content-view", and no
        // authentication at all (the /content-view/ route: its view id is the permission).
        std::function<ContentHttpHandler(ContentHttpHandler)> locked;
        // The TCP peer address of `req`, Server::peer_address
        // (req.remote_addr, the socket's own peer, or the test seam's address). The views classify it with
        // kaarne::is_loopback_peer, the predicate run_http's pre-request gate feeds lan_request_allowed, and bind a view
        // made from the network to it exactly. Never a header (Host, Origin, X-Forwarded-For). Takes only the device
        // channel's leaf seam mutex.
        std::function<std::string(const httplib::Request&)> peer_address;
    };

    // ---- views -----------------------------------------------------------------
    inline constexpr std::chrono::minutes kContentViewIdleExpiry{10};
    // A view ends this long after it was made, whatever
    // requests it had -- no request, polling included, moves it.
    inline constexpr std::chrono::minutes kContentViewAbsoluteLifetime{30};
    inline constexpr std::size_t kContentViewMaxPerPrincipal = 32;

    // The class of a socket peer address (ContentRouteHost::peer_address). Loopback
    // and Network as kaarne::is_loopback_peer splits them, for a numeric IPv4 literal (a.b.c.d) or IPv6 literal (hex
    // groups, `::`, an IPv4 tail, a %zone). Unknown is everything else: an empty address (httplib leaves
    // remote_addr empty when getpeername fails) or text that is not an address. An Unknown peer can neither make a
    // view (POST is 403 `forbidden`, nothing is made) nor be served one (the unknown-id 404; the view is not touched).
    // Test seam: Server::set_peer_address_for_test with any non-address text, e.g. "unreadable".
    enum class ContentPeerClass
    {
        Loopback,
        Network,
        Unknown,
    };
    [[nodiscard]] ContentPeerClass content_peer_class(std::string_view address);

    // Test seam: the view registry's clock is steady_clock::now() + this offset (expiry cases).
    // Returns the previous offset.
    std::chrono::seconds exchange_content_view_clock_offset_for_test(std::chrono::seconds offset);

    // The answers the daemon's own pre- and post-routing hooks
    // (HttpServer.cpp) give under /content-view/. Only a body-less GET is ever routed: httplib reads a
    // POST/PUT/PATCH/DELETE body (up to the payload cap) as soon as a route matches, and the route
    // needs no token, so every other request is refused in pre-routing, before a byte of its body is
    // read, with the route's own 404 and header set. No lock, no view lookup.
    inline constexpr std::string_view kContentViewPrefix = "/content-view/";
    // True for a request under the prefix that the route never serves: any method but GET, or a GET
    // that declares a body (Content-Length > 0 or any Transfer-Encoding).
    [[nodiscard]] bool content_view_refused_before_body(const httplib::Request& req);
    // The identical 404 serve_content_view gives such a request: the content 404 body under the
    // header set, <P> built from the id and Host (scheme http), or the closed policy when either
    // cannot stand in a source.
    void write_content_view_refusal(const httplib::Request& req, httplib::Response& res);
    // An answer (including the static-mount shape) to a /content-view/ target that does not already
    // carry a view policy -- httplib's own 400/414, a static file -- gets the header set with the
    // closed policy, replacing any Content-Security-Policy / Cache-Control it had.
    void ensure_content_view_headers(const httplib::Request& req, httplib::Response& res);

    // Registers the /api/content routes on `http` and returns the GET /content-view/ handler (host.locked around the
    // view route) WITHOUT registering it: the daemon's pre-routing hook calls it for every GET under
    // kContentViewPrefix, ahead of the static mount at "/" -- a route registered with http.Get
    // is only consulted after the mount, which would answer a file under <web root>/content-view/ itself.
    [[nodiscard]] ContentHttpHandler register_content_routes(RouteRecorder& http, ContentRouteHost host);
} // namespace kaarne::Mcp
