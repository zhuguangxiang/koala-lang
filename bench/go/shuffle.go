package main

import "fmt"

// iterative equivalent of Koala's tail-recursive shuffle: Koala applies TCO,
// Go has no tail calls and overflows its stack at this depth
func shuffle(a, b, c, d, e int) int {
	for a > 0 {
		a, b, c, d, e = a-1, e, d, c, b
	}
	return e
}

func main() { fmt.Println(shuffle(40_000_000, 1, 2, 3, 4)) }
