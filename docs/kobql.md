# KOBQL and saved review views

KOBQL is the deterministic, read-only query language for the Backboard review
surface. It exists so agents and humans can query backlog state with an
explicit, reproducible filter instead of ad hoc UI clicks or opaque
natural-language filtering.

KOBQL is a filter language only. It cannot mutate items, start agents, or
dispatch work, and there is no mutation path behind it.

## Syntax

A query is a space-separated list of `key:value` tokens:

```text
state:Ready type:Task topic:"Native Migration"
```

- Values that contain spaces must be quoted with double or single quotes.
- Repeating a key widens that dimension: `state:Ready state:Review` matches
  items in either state. Different keys narrow the result (logical AND).
- Keys are case-insensitive; values are matched as written.

## Supported filters

Only these five keys are implemented today:

| Key | Matches | Example |
| --- | --- | --- |
| `product` | Product slug | `product:kano-agent-backlog-skill` |
| `state` | Item state | `state:Review` |
| `type` | Item type | `type:Bug` |
| `text` (alias `q`) | Case-insensitive substring of id, title, body, product, or topic | `text:evidence` |
| `topic` | Topic membership by topic name | `topic:"Native Migration"` |

Multiple `text` tokens are joined with a space into one substring filter.
Multiple `topic` tokens must all match.

## Not yet supported

The original design (KOB-FTR-0002) also named `evidence`, `risk`, `blocker`,
`owner`, `age`, and `validation` filters. **These are not implemented.**
Using them does not silently degrade to a broader query; see fail-closed
behavior below. They remain future work and must not be documented or relied
on as working filters until they land with tests.

## Fail-closed behavior

Any token that is not a supported `key:value` pair — an unknown key, a bare
word without a colon, or an empty value — rejects the whole query:

```json
{
  "error": "Unsupported KOBQL token",
  "unsupported_tokens": ["owner:koa"],
  "read_only": true
}
```

No partial result is returned. This is deliberate: a query the system does
not fully understand must fail loudly instead of returning a plausible but
wrong item set.

## Bounded results

Results are bounded. When the caller does not supply a limit, KOBQL applies
a default limit of 200 items; the underlying item query additionally caps
any limit at 1000. The response carries `total` and `items`, plus the
original `kobql` string and `read_only: true`.

## Saved views

Saved views are named KOBQL queries for the common review lanes. They can be
listed and selected in the Webview, and each view exposes its underlying
KOBQL so the filter stays inspectable:

| View id | Title | KOBQL |
| --- | --- | --- |
| `ready-frontier` | Ready Frontier | `state:Ready type:Initiative type:Feature type:UserStory type:Task type:SubTask type:Bug` |
| `needs-review` | Needs Review | `state:Review` |
| `blocked-dirty` | Blocked/Dirty | `state:Blocked` |
| `stale-drift` | Stale/Drift | `state:InProgress` |
| `evidence-gap` | Evidence Gap | `state:Ready state:Review state:Done`, then filtered to items whose evidence detail is incomplete |

Legacy aliases are accepted when running a view: `ready-approval`,
`result-review`, `blocked`, `stale-inprogress`, and `missing-evidence` map
to the ids above. An unknown view id returns `Saved view not found`.

Note that `evidence-gap` is a saved view with a post-filter, not an
`evidence:` KOBQL key; the key itself is still unsupported.

## Natural-language preview

The command palette preview translates a small set of phrases (for example
"show ready tasks") into KOBQL and shows the generated query before anything
runs:

- The response includes `generated_kobql`, a read-only `preview` result, and
  `mutation_allowed: false`.
- A phrase with no recognized keyword fails closed with
  `Unsupported command phrase`.
- The preview is deterministic keyword mapping, not a model call, and it
  never executes a mutation.

## HTTP surface

The Webview service exposes the same operations read-only:

```text
GET /api/review/saved-views
GET /api/review/saved-views/{view-id}
GET /api/review/kobql?q=state:Review+type:Bug
```

An unsupported KOBQL token returns HTTP 400 with the error payload above; an
unknown saved view returns HTTP 404.
