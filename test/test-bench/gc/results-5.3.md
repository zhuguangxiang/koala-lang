# gh-146 5.3 cms release benchmarks

date: 2026-12-23T00:15:34+08:00, host: Linux 7.0.0-48-generic, bin: build/release/bin/koala

pause 单位 ms；cms pause=stw1+stw2/周期，stw pause=elapsed/周期；f1/f2=压力/缓冲回退次数

| run | mode | cycles | elapsed_mean | elapsed_max | pause_mean | pause_max | f1 | f2 |
|---|---|---|---|---|---|---|---|---|
| a1_cms_live10000 | cms | 18 | 2.258 | 3.808 | 0.054 | 0.284 | 0 | 0 |
| a1_cms_live50000 | cms | 15 | 4.186 | 7.752 | 0.077 | 0.242 | 0 | 0 |
| a1_cms_live100000 | cms | 9 | 6.340 | 7.057 | 0.079 | 0.332 | 0 | 0 |
| a1_cms_live200000 | cms | 7 | 11.632 | 18.070 | 3.970 | 13.826 | 2 | 0 |
| a1_stw_live10000 | stw | 21 | 1.349 | 1.398 | 1.349 | 1.398 | 0 | 0 |
| a1_stw_live50000 | stw | 36 | 2.067 | 2.128 | 2.067 | 2.128 | 0 | 0 |
| a1_stw_live100000 | stw | 20 | 4.091 | 4.406 | 4.091 | 4.406 | 0 | 0 |
| a1_stw_live200000 | stw | 12 | 7.319 | 8.568 | 7.319 | 8.568 | 0 | 0 |
| a2_cms_gs0 | cms | 29 | 1.453 | 2.371 | 0.027 | 0.056 | 0 | 0 |
| a2_cms_gs200 | cms | 32 | 1.643 | 2.529 | 0.026 | 0.077 | 0 | 0 |
| a2_cms_gs1000 | cms | 14 | 5.255 | 6.589 | 0.081 | 0.176 | 0 | 0 |
| a2_cms_gs4000 | cms | 10 | 12.991 | 16.719 | 6.317 | 15.961 | 4 | 0 |
| a2_stw_gs0 | stw | 29 | 1.216 | 1.388 | 1.216 | 1.388 | 0 | 0 |
| a2_stw_gs200 | stw | 32 | 1.322 | 1.374 | 1.322 | 1.374 | 0 | 0 |
| a2_stw_gs1000 | stw | 54 | 2.130 | 2.408 | 2.130 | 2.408 | 0 | 0 |
| a2_stw_gs4000 | stw | 17 | 8.256 | 9.018 | 8.256 | 9.018 | 0 | 0 |
| b_cms_max2M | cms | 133 | 0.530 | 0.994 | 0.530 | 0.994 | 133 | 0 |
| b_cms_max512K | cms | 800 | 0.110 | 0.253 | 0.110 | 0.252 | 800 | 0 |

## C: throughput (@bench mean of 5, warmup 2; ms)

### c_cms_jit0_max8M
```
Benchmark results:

  Name                      Min         Max        Mean  Rounds
  -----------------  ----------  ----------  ----------  ------
  bench_alloc          7.970 ms   11.016 ms    9.159 ms  5
  bench_field_write    9.956 ms   10.165 ms   10.037 ms  5
  bench_list_append    8.919 ms    9.389 ms    9.174 ms  5

```

### c_cms_jit0_max256M
```
Benchmark results:

  Name                      Min         Max        Mean  Rounds
  -----------------  ----------  ----------  ----------  ------
  bench_alloc          4.403 ms    4.492 ms    4.438 ms  5
  bench_field_write   10.472 ms   10.726 ms   10.606 ms  5
  bench_list_append    7.042 ms    7.326 ms    7.197 ms  5

```

### c_cms_jit1_max8M
```
Benchmark results:

  Name                      Min         Max        Mean  Rounds
  -----------------  ----------  ----------  ----------  ------
  bench_alloc          6.771 ms    9.952 ms    7.999 ms  5
  bench_field_write    3.989 ms    4.175 ms    4.101 ms  5
  bench_list_append    6.511 ms    7.422 ms    6.843 ms  5

```

### c_cms_jit1_max256M
```
Benchmark results:

  Name                      Min         Max        Mean  Rounds
  -----------------  ----------  ----------  ----------  ------
  bench_alloc          3.261 ms    3.361 ms    3.314 ms  5
  bench_field_write    3.931 ms    4.130 ms    4.015 ms  5
  bench_list_append    4.906 ms    5.314 ms    5.115 ms  5

```

### c_stw_jit0_max8M
```
Benchmark results:

  Name                      Min         Max        Mean  Rounds
  -----------------  ----------  ----------  ----------  ------
  bench_alloc          7.095 ms    9.503 ms    8.152 ms  5
  bench_field_write   10.748 ms   11.156 ms   10.903 ms  5
  bench_list_append    7.902 ms    8.693 ms    8.301 ms  5

```

### c_stw_jit0_max256M
```
Benchmark results:

  Name                      Min         Max        Mean  Rounds
  -----------------  ----------  ----------  ----------  ------
  bench_alloc          6.985 ms    9.167 ms    7.864 ms  5
  bench_field_write   10.156 ms   10.584 ms   10.380 ms  5
  bench_list_append    8.152 ms    8.537 ms    8.387 ms  5

```

### c_stw_jit1_max8M
```
Benchmark results:

  Name                      Min         Max        Mean  Rounds
  -----------------  ----------  ----------  ----------  ------
  bench_alloc          5.779 ms    7.956 ms    6.672 ms  5
  bench_field_write    3.897 ms    4.392 ms    4.072 ms  5
  bench_list_append    5.820 ms    6.786 ms    6.374 ms  5

```

### c_stw_jit1_max256M
```
Benchmark results:

  Name                      Min         Max        Mean  Rounds
  -----------------  ----------  ----------  ----------  ------
  bench_alloc          5.781 ms    7.728 ms    6.580 ms  5
  bench_field_write    3.658 ms    4.039 ms    3.919 ms  5
  bench_list_append    5.641 ms    6.667 ms    6.131 ms  5

```

