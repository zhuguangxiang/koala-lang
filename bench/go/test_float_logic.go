package main

import "fmt"

func testFloatLogic(n int) float64 {
	res := 0.0
	i := 0
	for i < n {
		res += 1.1
		if res >= 50.0 {
			res -= 40.0
		}
		i++
	}
	return res
}

func main() { fmt.Println(testFloatLogic(100_000_000)) }
