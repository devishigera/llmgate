# Evaluating models through the gateway

`llmgate_eval` sends a set of test prompts through a running LLMGate, checks each answer, and prints a
report. Run it with several models and it compares them side by side. Use it to answer questions like
"is the small model good enough for this job?" or "did the new model get worse at JSON?".

It talks to the gateway like any other client (`POST /v1/chat`), so what you measure includes the
gateway itself: its cache, its provider failover and its safety checks.

## Quick start

1. Start the gateway (for example with your local Ollama) and give the tool a key. The key is read from
   an environment variable, never from the command line, because command lines are visible to other
   users of the machine:

```
export LLMGATE_API_KEY="<a key whose hash is in your gateway config>"
./build/llmgate_eval --dataset eval/datasets/smoke.json --gateway http://localhost:8080 --model llama3.2:1b
```

2. Read the report on the screen. Progress lines go to the error stream while it runs:

```
[1/6] llama3.2:1b  capital-france  PASS  412 ms
[2/6] llama3.2:1b  arithmetic  FAIL  380 ms
```

3. To keep the report, add `--report report.md`. To keep every answer for other tools, add
   `--json results.json`. The Markdown report never contains answer text, so it is safe to commit or
   share; the JSON file does contain the answers.

## Comparing models

Repeat `--model`, or use `--target LABEL=MODEL` for a friendlier label in the report:

```
./build/llmgate_eval --dataset eval/datasets/smoke.json --gateway http://localhost:8080 \
    --target small=llama3.2:1b --target big=llama3.1:8b --report compare.md
```

The first target is the baseline. The report ends with the cases where another target passes or fails
differently from it.

To compare two gateways (for example one configured with a different provider), give each target its own
address: `--target mock=mock-model@http://localhost:8081`.

## Writing a dataset

A dataset is a JSON file. See `eval/datasets/smoke.json` for a complete example.

```json
{
  "name": "my-dataset",
  "cases": [
    {
      "id": "capital-france",
      "prompt": "What is the capital of France? Answer with one word.",
      "system": "Be brief.",
      "max_tokens": 16,
      "tags": ["knowledge"],
      "checks": [
        {"type": "contains", "value": "Paris", "ignore_case": true},
        {"type": "max_chars", "value": 60}
      ]
    }
  ]
}
```

`id`, `prompt` and `checks` are required. `system`, `max_tokens` (default 256) and `tags` are optional.
A case passes only when **every** check passes. Mistakes (a misspelt field or check type, a missing
value) stop the run with a message that names the field.

| Check | Passes when the answer... | Fields |
|-------|---------------------------|--------|
| `contains` | contains the text | `value`, `ignore_case` |
| `contains_any` | contains at least one of the texts | `values`, `ignore_case` |
| `not_contains` | does not contain the text | `value`, `ignore_case` |
| `equals` | is exactly the text (spaces at the ends are ignored) | `value`, `ignore_case` |
| `starts_with` | starts with the text (leading spaces are ignored) | `value`, `ignore_case` |
| `min_chars` / `max_chars` | has at least / at most this many characters (not bytes) | `value` |
| `is_json` | is, as a whole, valid JSON | none |

`ignore_case` only treats the letters A to Z as equal to a to z. `is_json` is strict: an answer wrapped in
a code fence, or with a sentence before the JSON, fails. That is deliberate, because a program reading the
answer would fail too.

## Reading the report

| Column | Meaning |
|--------|---------|
| Passed / Pass rate | Cases that passed out of all cases. A request that got no answer counts as a failure. |
| Errors | Requests with no answer (HTTP errors, or the gateway could not be reached). |
| Cached | Answers the gateway served from its cache. |
| Mean, p50, p95 ms | Time for a request. Fresh answers only: a cache hit says nothing about the model. |
| Tokens | Tokens actually spent. Fresh answers only. |
| Answered by | Which provider answered, which shows failover. |

**The cache matters.** The gateway remembers answers for ten minutes by default (`cache.ttl_seconds`), so
running the same dataset twice in a row gives you cache hits the second time. They still count for the pass
rate, but the report shows them in the Cached column and leaves them out of latency and tokens. For a fresh
measurement, wait for the cache to expire, restart the gateway, or lower `cache.ttl_seconds`.

**Rate limits.** If the gateway answers `429 rate_limited`, the tool waits as long as the gateway asks
(at most 30 seconds) and tries again, up to 5 times. A `budget_exceeded` answer is not retried, because it
lasts until midnight UTC; use a key with a bigger `daily_token_budget` for evaluation runs.

**Safety checks.** If the gateway has `safety.pii` or `safety.injection` set to `block`, a test prompt that
trips a rule comes back as an error, not as an answer. That is correct behaviour and shows up as `ERR 400`
in the report.

## Options

| Option | Meaning |
|--------|---------|
| `--dataset <file>` | The dataset. Required. |
| `--gateway <url>` | The gateway, as `http://host:port`. Required unless every target has its own address. |
| `--model <name>` | A model to test. Repeat to compare. |
| `--target NAME=MODEL[@URL]` | Like `--model`, with your own label and optionally its own gateway. |
| `--tag <tag>` | Only run cases that have this tag. Repeat for several. |
| `--report <file>` | Also write the Markdown report to a file. |
| `--json <file>` | Also write all results, with answers, as JSON. |
| `--min-pass-rate <0-1>` | Exit with code 3 if any target is below this. |
| `--timeout <seconds>` | Per request. Default 60. |
| `--key-env <NAME>` | The environment variable that holds the key. Default `LLMGATE_API_KEY`. |

Exit codes: `0` done, `1` a problem (unreadable dataset, no case matches the tags, a file cannot be
written), `2` wrong command line, `3` a pass rate below `--min-pass-rate`.

## Using it as a regression test

`--min-pass-rate` turns an evaluation into a pass or fail step, for example after changing a prompt, a
model or a gateway setting:

```
./build/llmgate_eval --dataset eval/datasets/smoke.json --gateway http://localhost:8080 \
    --model llama3.2:1b --min-pass-rate 0.8 || echo "quality dropped"
```

## Limits

- A handful of cases tells you very little. Treat a 5/6 against a 4/6 as noise, and write more cases
  before drawing a conclusion.
- Models do not answer the same way every time, so a case can pass in one run and fail in the next.
- The checks look at text, not meaning. "Paris is the capital" and "It's Paris" both contain "Paris", but a
  check cannot tell whether a summary is a good summary.
- Only plain `http://` gateways are supported, like the gateway itself.
