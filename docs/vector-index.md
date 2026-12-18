# Vector indexes

The semantic cache (see `semantic-cache.md`) has to answer one question quickly: *which stored question
is most like this one?* Each question is a vector (a list of a few hundred numbers); "most like" means the
largest cosine similarity. LLMGate has two ways to find it, behind the same `VectorIndex` interface.

| | `BruteForceIndex` | `HnswIndex` |
|---|---|---|
| search | compares the query with **every** stored vector | walks a graph of similar vectors, looking at a few dozen |
| answer | always exactly right | *almost* always right (see "recall") |
| search time | grows with the number of vectors | grows slowly (roughly with its logarithm) |
| adding a vector | instant | slower (it must find the new vector's neighbours) |
| config | `"index": "brute_force"` (default) | `"index": "hnsw"` |

## How HNSW works

Imagine finding the person in a huge crowd who looks most like a photo. Brute force looks at every face.
HNSW instead gives every person a list of a few look-alikes ("links") and starts at a random person: it
asks "which of your look-alikes is closer to the photo?", steps to that one, and repeats until nobody in the
list is closer. To make the first steps long, there are a few extra *layers* above the bottom one, each
containing a random sample of the people (about 1 in 16 per layer); the search takes big strides in the
upper layers and fine steps at the bottom.

Two settings control quality (`HnswOptions`, defaults in brackets): `m` (16) is the number of links per
vector, and `ef_search` (50) is how many candidates a search keeps in mind. More of either means better
answers and slower searches.

**Recall** is how many of the true top-k the index returned. A recall of 100% means it found exactly what
brute force would have.

**Removing** a vector marks it as removed but keeps it in the graph (other vectors' links pass through it).
When more than half of the graph is such leftovers it is rebuilt from the live vectors.

## Measured

`llmgate_index_bench` builds both indexes from made-up vectors (clusters in a small hidden space, like real
text embeddings) and prints a table:

```
./build-macos/llmgate_index_bench --count 20000 --dim 128 --ef 10,50,100,200
```

20 000 vectors, 128 dimensions, k = 10, on a MacBook Air M2 in the default **Debug** build (not optimized,
so every number is slower than it would be in a Release build; the *ratios* are what matter):

| index | build (ms) | search (µs) | speed-up | recall@10 |
|---|---|---|---|---|
| brute force | 54.7 | 9054.0 | 1.0x | 100.0% |
| hnsw ef_search=10 | 18621.9 | 134.9 | 67.1x | 97.9% |
| hnsw ef_search=50 | 18451.9 | 280.9 | 32.2x | 100.0% |
| hnsw ef_search=100 | 18808.2 | 385.8 | 23.5x | 100.0% |
| hnsw ef_search=200 | 18523.6 | 515.0 | 17.6x | 100.0% |

(An optimized Release build on another machine gave 970 µs for brute force and 70 µs for `ef_search=50`:
about 14x. Run the tool yourself, ideally with `-DCMAKE_BUILD_TYPE=Release`, to see your own numbers.)

Things to take from it:

* At this size HNSW answers an order of magnitude faster, but building it takes seconds (about 18 s for
  20 000 vectors in the Debug build; adds are the expensive part). A search that finds the wrong neighbour costs a missed cache hit, not a wrong
  answer, because the threshold still has to be met.
* Data matters. On vectors that are pure random noise in 128 dimensions (every vector almost equally far
  from every other one) recall was only 53% at `ef_search=50`. No approximate index does well there; real
  text embeddings are not like that.

## Which one to use

The semantic cache keeps one index **per scope** (team + model + system prompt + max_tokens), with at most
`capacity` answers in total. Up to a few thousand questions per scope, brute force is already fast
(well under a millisecond) and exact: keep the default. Choose `"hnsw"` when one scope holds tens of
thousands of questions.
