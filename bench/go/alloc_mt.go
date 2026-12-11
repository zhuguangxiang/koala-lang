package main

import "fmt"

// Concurrent small-object allocation, Go analogue of bench/alloc_mt.kl.
// K goroutines each allocate N short-lived Points (garbage-heavy, nothing
// retained) and sum a field. The per-goroutine global sink slot forces &Point
// to escape to the heap (otherwise escape analysis stack-allocates it and there
// is no GC work), matching koala where every Point is a heap object. GOMAXPROCS
// sets the parallelism, like KOALA_THREADS for koala.
// Output is deterministic: total = N*K*(K-1)/2 + K*N*(N-1)/2.

type Point struct{ x, y int }

const K = 8
const N = 500000

var sinks [K]*Point

func worker(id, seed int, ch chan<- int) {
	s := 0
	for i := 0; i < N; i++ {
		p := &Point{seed + i, i}
		sinks[id] = p // escape to heap; the previous point becomes garbage
		s += p.x
	}
	ch <- s
}

func main() {
	ch := make(chan int, K)
	for t := 0; t < K; t++ {
		go worker(t, t, ch)
	}
	total := 0
	for t := 0; t < K; t++ {
		total += <-ch
	}
	fmt.Println(total)
}