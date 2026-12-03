# Firmware change for the comparison with the switch's own remedies

`bench_b.patch` is the change behind the runs of Section 5.4 of the thesis that set BERPS against flow control (PAUSE)
and strict priority, for example `t939`, `t973` and `t1100`. It is not part of the normal firmware. Apply it from the
root of the repository:

```sh
git apply patches/switch-remedies/bench_b.patch
```

It adds two build knobs. With neither of them set, the added code compiles away.

| Knob | Default | Effect |
|---|---|---|
| `BERPS_ETH_RX_PAUSE` | 0 | 1 = the board advertises symmetric pause and obeys PAUSE frames |
| `BERPS_PHASE_PCT` | 100 | scales each node's slot offset: 100 = in its slot, 0 = all nodes start at the cycle boundary |

Flow control and the priority classes also have to be set on the switch.

`BERPS_PHASE_PCT` is also the setting of the phase sweep. The registry rows that name `phase_sweep2.patch` used the
same change.
