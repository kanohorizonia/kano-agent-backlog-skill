# Backlog artifact registry v1

KOB-TSK-0165 supplies the native contract for KOA-TSK-0483. One product owns
each registry. A family groups revisions across owner items in that product.
Every publication starts as a candidate. Only `promote` creates a baseline.

- [Operation names, flags, limits and errors](../references/artifact-cli.v1.json)
- [Response and record schema](../references/artifact-registry.schema.json)
- [Example responses](../references/artifact-registry.fixture.json)

Use the native `kano-backlog` executable or its `kob` launcher. Each operation
writes one `kob.artifact.v1` JSON document. Supply a product explicitly.
With project config, use `kob --path PROJECT artifact ... --product PRODUCT`.
With an explicit provider binding, use `--backlog-root ROOT --product SLUG`
on the leaf command. This selects exactly `ROOT/products/SLUG`, even if an
ancestor has a different project config. Mutations require `--agent`.
Bind roots and workspaces in the provider. Never forward a chat-supplied
local path. Use an argument vector and a fresh output directory per work order.

## Publish and find

Stage a disposable file at `artifacts/_incoming/design.html` under the
selected product. The inbox stays caller-owned. Use `--inbox-name design.html`
with a different `--filename` per revision to reuse one staging slot and keep
the original names. For parallel producers use separate slots and an expected
digest. KOB verifies and stores its own controlled pair. It never edits
the owner Markdown or appends a draft to the worklog.

```sh
kob artifact publish --product sample --agent designer --item-id SMP-TSK-0001 \
  --family prototype --kind html-prototype --artifact-version V10 \
  --filename design.html --media-type text/html --keep-last 3

kob artifact list --product sample --item-id SMP-TSK-0001 --limit 25
kob artifact search --product sample --filename design.html --artifact-version V10
kob artifact search --product sample --query "prototype design" --kind html-prototype
kob artifact resolve --product sample --family prototype --channel candidate
kob artifact resolve --product sample --family prototype --channel accepted
kob artifact show --product sample --artifact-id "$ID"
kob artifact status --product sample --artifact-id "$ID"
```

Exact filters intersect. Select by display ID or UID with `--item-id` on reads.
`--filename` matches the source or restored name.
Search splits `--query` on whitespace and requires every term in the record's
identity, owner, family, kind, names, version, media type or channel. ASCII
case folds only for these terms. No payload or historical worklog is searched.
Pages use descending publication sequence and an exclusive
`--before-sequence` cursor from `next_before_sequence`.

Resolution uses the newest committed sequence in one matching family. Without
an explicit version, ID or channel it selects a candidate. Exact version and ID
can also find an accepted record. Accepted resolution follows the most recent
explicit promotion. Earlier accepted records stay protected. A missing baseline
returns `no_baseline`. Multiple matching families return `ambiguous_artifact`.
Latest never depends on filenames, mtimes or directory enumeration.

A version label is unique within the product and family, including retired
versions. A matching retry returns the original identity and sequence. Different
content or locator returns `version_conflict`. Identity is `art-` plus SHA-256 of
the compact JSON array of product, item UID, family, version, kind, source
filename, source media type, named filename, stored digest and named digest,
in that order. The issuing registry owns ordering and lifecycle decisions.
Consumers should carry the returned ID and digests unchanged.

## Import controlled blobs and materialize

Register the existing pair in place. The locator is derived from
`artifacts/<item-id>/blobs/<blob-id>/{manifest.json,payload.bin}` under the
product. The manifest must bind the same product, item, blob ID, original
filename, MIME type, size and digest. The older `koa.book_note.staged_png.v1`
uses `artifact_id` alone. `koa.artifact.blob.v1` requires matching
`artifact_id` and `blob_id`. External pairs remain outside KOB's deletion authority.

```sh
kob artifact register --product sample --agent importer --item-id SMP-TSK-0001 \
  --family prototype --kind html-prototype --artifact-version V9 \
  --blob-id blob-sample --entry design.html \
  --expected-sha256 "$ZIP_SHA" --expected-materialized-sha256 "$HTML_SHA"

kob artifact materialize --product sample --artifact-id "$ID" \
  --workspace "$ASSIGNED_DIRECTORY" --expected-sha256 "$ZIP_SHA" \
  --expected-materialized-sha256 "$HTML_SHA"
```

The ZIP digest and byte count describe `payload.bin`. The
`materialized_sha256` and `materialized_byte_count` fields describe
`receipt.relative_path`, always the exact safe basename. For raw files both
pairs match. KOB rechecks the immutable manifest and payload before publishing
a verified file without replacement. It never launches the content.

- Manifests are bounded to 64 KiB, payloads to 32 MiB and named output to 64 MiB.
- `--entry` selects one root-level `.html` member in a single-disk ZIP32
  archive. Stored and raw DEFLATE members are supported, including bounded
  data descriptors and common timestamp and ownership fields. KOB checks
  local and central records, sizes, CRC and full input consumption. Encrypted,
  multi-member, ZIP64, linked, renamed, commented or unsupported archives fail
  closed. Other artifact kinds without `--entry` restore the opaque file.
- Use portable printable ASCII basenames up to 180 bytes. Paths, hidden names,
  drive syntax, devices, trailing spaces and trailing dots are rejected.
  IDs, families, versions, agent names and protection keys use letters,
  digits, underscores, hyphens and interior dots, up to 128 characters.
- Use an existing directory outside product storage. Traversal, symbolic
  links, Windows reparse points, hard-linked sources and existing output
  names are rejected. Supply the stored SHA-256 on every materialization.

## Work-order admission

1. Resolve once on the authoritative node. Require the requested channel.
   Capture `artifact_id`, `item_uid`, `version`, both hashes and the filename.
2. Acquire a lease on that ID before transport. If cleanup won the race,
   `artifact_retired` blocks admission. A new resolve needs a new selection.
3. Query `status` and verify presence and permissions on the assigned node.
   A retired ID returns `retirement` instead of a live `artifact`. Block on
   missing bytes, mismatched identity or digest, or unproven required sync.
   Materialize by ID and pass the receipt and workspace-relative name to the
   worker. Never resolve latest a second time to select worker input.
4. Release by ID and lease ID on completion, cancellation or failed dispatch.
   Before expiry, acquire an overlapping lease if work continues. Lease
   duration is 1–86400 seconds. A crashed caller loses protection on expiry.
   Use a named reference for a dependency that must outlive any active job.

```sh
kob artifact lease acquire --product sample --artifact-id "$ID" --agent koa \
  --holder work-17 --ttl-seconds 3600 --expected-sha256 "$ZIP_SHA"
kob artifact lease release --product sample --artifact-id "$ID" --agent koa --lease-id "$LEASE"
kob artifact reference add --product sample --artifact-id "$ID" --agent koa --reference SMP-TSK-0002
kob artifact reference remove --product sample --artifact-id "$ID" --agent koa --reference SMP-TSK-0002
kob artifact pin --product sample --artifact-id "$ID" --agent reviewer --reference review-1
kob artifact unpin --product sample --artifact-id "$ID" --agent reviewer --reference review-1
kob artifact promote --product sample --artifact-id "$ID" --agent reviewer --expected-sha256 "$ZIP_SHA"
```

Pins and references are independent sets. Removing one key cannot release
another. Prose mentions, superseded links and ordinary worklog history have
no retention effect. Promotion and acquisition verify content under the lock.

## Retention and recovery

```sh
kob artifact policy set --product sample --family prototype --keep-last 3 --agent designer
kob artifact retention plan --product sample --family prototype
# Review every entry and eligible_ids before passing the returned plan_hash.
kob artifact retention apply --product sample --family prototype --agent operator \
  --plan-hash "$REVIEWED_HASH" --confirm
```

The default window is three unprotected local candidates. A new publication
can set the family window with `--keep-last` (1–1000). Omit it to inherit.
Accepted, pinned, leased, explicitly referenced and external records have
separate protection reasons and do not consume the window. Add the same
`--artifact-id` to plan and apply for one exact target. Ranking still covers
the entire family. Publication alone never runs cleanup.

SQLite serializes operations per product. Apply recomputes the plan, including
the family revision, identities, digests, reasons, protections and eligible IDs.
A changed decision or revision returns `stale_plan`. Retirements commit before
reclamation. KOB then checks for other live owners of the same local blob
and verifies the exact pair before removing only those two managed files.
No directory tree is recursively deleted. The compact tombstone retains
identity, order, hash, approval, actor and time. A failed removal returns
`cleanup_pending`. Inspect the exact pair and replay the same approved request.
Status reports the pending fence. Replays never select additional revisions.

If publication stops before the registry commit, the record is invisible.
Retry the same request with unchanged inbox bytes. KOB verifies any existing
part of the content-addressed pair and fills missing files. It never overwrites
conflicting bytes. Unpublished partial files and abandoned temporary output
are outside automatic reclamation. Recover them by exact retry or inspect them
separately. Back up the local registry and managed pairs together while idle.

## Persistence, Git and transport

The registry lives at `artifacts/registry.local/registry.sqlite3` in the
product. Its sibling `blobs/<blob-id>/` uses the KOA manifest and payload
layout. Revisions with the same owner, source name, type and bytes share a
pair. The directory self-excludes from Git and the canonical backlog ignores
`*.local` and its staging inbox. The registry owns leases, dependencies and
publication order. Rebuilding the disposable work-item metadata index cannot
reconstruct or erase those records.

`publication.local` reports `present` or `missing` from file presence.
`publication.git` is `excluded` for managed storage. For external pairs,
explicit `status` reports `untracked` if either file lacks an index entry,
`pending` for a difference from HEAD, `committed` for a tracked clean pair
or `unknown` if the check is unavailable. Other operations report `unknown`
for external Git state. `publication.remote` remains `unknown` until a
separate transport receipt proves delivery. Local status never proves a push
or availability on another node.

The canonical backlog inspection found 332 tracked payloads at
`5b1828835f95d0f2a0da0b947698f3d146274d78`. Existing pairs can travel with
the backlog repository after commit, push and checkout. Git history keeps old
bytes. Register only selected existing pairs, preserving their payload and
manifest. For KINFG use family `gui-prototype`, kind `html-prototype` and
three disposable candidates. V15.6 is a candidate only. Do not infer or
backfill a baseline from a worklog.

For new drafts, keep the inbox and registry local. To distribute a selected
revision, use KOA's governed blob stage/commit or reviewed export and register
the matching pair on the receiving node with identical metadata. Check the
returned identity, both digests and filename. Keep the issuing node's lease
through handoff. A replica's local sequence, pins and leases are independent.
There is no distributed lock or automatic Git publication. Work-order routing
and transport verification belong to KOA-TSK-0483.

## Compatibility and verification

Consumers must check `schema`, `operation`, `ok` and the exit code. Success
exits 0, operation failures exit 1 and usage failures exit 2. Branch on
`error.code`, ignore additive fields and reject unknown major versions.
Unknown errors fail closed. The command contract enumerates stable codes.

Build with `pixi run build-release`. Run CTest for `KOB-TSK-0165` in the
selected Release preset. The native test exercises 105 drafts, named and
corrupt ZIPs, older PNGs, shared payloads, lease expiry, stale plans, interrupted
cleanup and concurrent native CLI processes using isolated fixtures.
