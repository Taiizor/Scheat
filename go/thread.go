package scheat

import (
	"runtime"
	"sync"
	"sync/atomic"
)

const maxThreads = 64

func fixThreads(t int) int {
	if t <= 0 {
		t = runtime.GOMAXPROCS(0)
	}
	return min(t, maxThreads)
}

// parallel runs fn(i) for i in [0, count) on up to `threads` goroutines and
// returns the error of the first (by number) call that failed. The calls must
// not depend on each other, so that the number of threads cannot matter.
func parallel(threads, count int, fn func(i int)) error {
	errs := make([]error, count)
	var next atomic.Int64
	run := func() {
		for {
			i := int(next.Add(1)) - 1
			if i >= count {
				return
			}
			errs[i] = protect(func() { fn(i) })
		}
	}
	var wg sync.WaitGroup
	for range min(threads, count) - 1 {
		wg.Go(run)
	}
	run()
	wg.Wait()
	for _, err := range errs {
		if err != nil {
			return err
		}
	}
	return nil
}
