package main

import "fmt"

func testLogicChain(n int) int {
	i, score := 0, 0
	for i < n {
		if i%2 == 0 {
			score += 1
		}
		if i%3 != 0 {
			score += 2
		}
		if i < 5000 {
			score += 1
		}
		if i >= 1000 {
			score -= 1
		}
		i++
	}
	return score
}

func main() { fmt.Println(testLogicChain(100_000_000)) }
