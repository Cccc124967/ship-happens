package guard

import "time"

type window struct {
	hits      []time.Time
	span      time.Duration
	throttled bool
}

// bucket is called while mu is held. Each bucket retains at most its threshold.
func (g *Guard) bucket(key string, span time.Duration, now time.Time) *window {
	if g.sweptAt.IsZero() || now.Sub(g.sweptAt) >= time.Minute {
		for name, bucket := range g.windows {
			if len(bucket.hits) == 0 || !bucket.hits[len(bucket.hits)-1].Add(bucket.span).After(now) {
				delete(g.windows, name)
			}
		}
		g.sweptAt = now
	}
	bucket := g.windows[key]
	if bucket == nil {
		bucket = &window{span: span}
		g.windows[key] = bucket
	}
	expired := 0
	for expired < len(bucket.hits) && !bucket.hits[expired].Add(span).After(now) {
		expired++
	}
	if expired > 0 {
		copy(bucket.hits, bucket.hits[expired:])
		bucket.hits = bucket.hits[:len(bucket.hits)-expired]
		bucket.throttled = false
	}
	return bucket
}
