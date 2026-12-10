package main

import "fmt"

func testFloatArith(n int) float64 {
	res := 0.0
	step := 1.1
	i := 0
	for i < n {
		res = res + step
		i = i + 1
	}
	return res
}

func main() { fmt.Println(testFloatArith(100_000_000)) }
