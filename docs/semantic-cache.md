# Semantic cache

The ordinary cache only helps when a question is repeated *exactly*. The semantic cache also helps when
the same question is asked in different words:

```
"What is the capital of France?"      -> asks the model, answer stored
"which city is France's capital"      -> found in the semantic cache, the model is not called
```

It is **off by default**.

## How it works

1. The question is turned into a list of numbers (a *vector*) by an *embedding model*. Questions that mean
   the same end up as vectors that point the same way.
2. The vectors of earlier questions are kept in an index. The new vector is compared with them using
   cosine similarity (1 = same direction, 0 = unrelated).
3. If the best earlier question is at least `threshold` similar and its answer has not expired, that
   answer is sent back with `"cached": true`. Otherwise the model answers as usual and the new question
   and answer are stored.

## Turning it on

```json
"semantic_cache": {
  "enabled": true,
  "embedder": "ollama",
  "url": "http://localhost:11434",
  "model": "nomic-embed-text",
  "threshold": 0.92,
  "capacity": 1000,
  "ttl_seconds": 600
}
```

| field | default | meaning |
|---|---|---|
| `enabled` | `false` | turn the feature on |
| `embedder` | `"ollama"` | `"ollama"` (a real embedding model) or `"hashing"` (no model, see below) |
| `url`, `model` | `http://localhost:11434`, `nomic-embed-text` | the Ollama server and model (ollama only). Run `ollama pull nomic-embed-text` first |
| `timeout_ms` | `10000` | longest wait for an embedding (ollama only). Ollama loads the model on first use (and again after it has been idle for about 5 minutes), which can take several seconds |
| `dimensions` | `256` | vector size (hashing only) |
| `threshold` | `0.92` | how similar two questions must be: above 0, at most 1. Higher = stricter |
| `index` | `"brute_force"` | how earlier questions are searched: `"brute_force"` (exact) or `"hnsw"` (faster for very many entries, see `vector-index.md`) |
| `capacity` | `1000` | most answers kept, over all teams; the oldest are dropped first |
| `ttl_seconds` | `600` | how long an answer may be reused |

The `hashing` embedder needs no model. It matches questions that use the same words (ignoring capital
letters and punctuation), but it does **not** understand meaning: "car" and "automobile" are unrelated to
it. Use it for tests or as a no-dependency baseline.

## Which requests use it

Only a request that is **one question**: an optional system message followed by one user message. A
longer conversation depends on its whole history, so "similar" cannot be judged; it still benefits from
the exact cache.

For two requests to share an answer they must also be identical in everything else that shapes the
answer: **same team**, same `model`, same `max_tokens` and same system message. One team can never get
another team's answer. Streaming and non-streaming requests share entries.

The text that is compared has already been through the safety step (see `safety.md`), so with
`"pii": "redact"` personal data is replaced by `[EMAIL]` etc. *before* it is embedded or stored.
A request that safety refuses never reaches the cache.

## When the embedding model is down

The semantic cache never makes a request fail. If the embedding cannot be made (Ollama is stopped, slow
or answers nonsense) the request simply goes to the normal path. After a failure the gateway does not
call the embedding model again for 30 seconds, so a dead model costs one timeout, not one per request.

If the metric shows many `error` or `skipped` results, look for the `semantic_embed_failed` log line. The
usual cause is Ollama loading the model for the first time: raise `timeout_ms`, or keep the model loaded
with `OLLAMA_KEEP_ALIVE` (for example `OLLAMA_KEEP_ALIVE=1h ollama serve`).

## What you can see

* Response: `"cached": true`, as for any cache hit. The `provider` is the one that gave the original answer.
* Log line: `"semantic_hit": true` (only when the answer came from this cache). The question text is never logged.
* Metrics: `llmgate_semantic_cache_total{result="hit|miss|error|skipped"}`. `error` = the embedding model
  failed on this request; `skipped` = no embedding was tried (the 30 s pause after a failure, or text
  with nothing to embed). A semantic hit also counts in `llmgate_cache_hits_total`.
* Log: when the embedding model fails, one warning line `semantic_embed_failed` with a `reason`
  (for example `embedding timed out after 10000 ms`), at most once per pause. The question text is never logged.
* Startup: a `config: semantic_cache ...` line and a `semantic cache on (...)` note.

## Choosing the threshold

Too low and different questions get each other's answers ("capital of France" vs "capital of Spain" are
very close in meaning-space!). Too high and it rarely helps. Start at `0.92`, try the questions you
really get, and raise it if you ever see a wrong reuse. Questions that differ in a single important word
(a name, a number) are the risky ones; the answer cache cannot know which word matters.

## Limits

* Entries are kept in memory and lost on restart; each lookup compares against every stored question of the
  team's scope (fast up to a few thousand entries; faster indexes are a later task).
* The same-meaning test is only as good as the embedding model.
