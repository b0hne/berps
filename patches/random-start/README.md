# Firmware change for the random starts

`spread_poisson.patch` is the change behind the runs in which the nodes send without windows and start at random times
(`t503` to `t802` and `t807` to `t935`; Figure 4.7 of the thesis). It is not part of the normal firmware. Apply it from
the root of the repository:

```sh
git apply patches/random-start/spread_poisson.patch
```

It adds one build setting:

| Setting | Default | Effect |
|---|---|---|
| `BERPS_SPREAD_PCT` | -1 (off) | W = every node starts at a random tick within the first W % of the cycle, new in every cycle |

What each node offers stays the same. With the setting off, the added code compiles away.
