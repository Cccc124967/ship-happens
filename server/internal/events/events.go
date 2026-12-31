//go:build linux

// Package events fans account-scoped change notifications out to the SSE
// streams of every logged-in device. Publishing never blocks: a stalled client
// misses the notification and refreshes when it reconnects.
package events

import "sync"

// MaxStreams caps concurrent event streams per account.
const MaxStreams = 4

// Hub keeps the streams of every account.
type Hub struct {
	mu     sync.Mutex
	subs   map[int64]map[chan struct{}]struct{}
	closed bool
	done   chan struct{}
}

func New() *Hub {
	return &Hub{subs: make(map[int64]map[chan struct{}]struct{}), done: make(chan struct{})}
}

// Subscribe registers one stream. The boolean is false when the account already
// has MaxStreams open or the hub is shutting down.
func (h *Hub) Subscribe(userID int64) (<-chan struct{}, func(), bool) {
	stream := make(chan struct{}, 4)
	h.mu.Lock()
	if h.closed || len(h.subs[userID]) >= MaxStreams {
		h.mu.Unlock()
		return nil, func() {}, false
	}
	if h.subs[userID] == nil {
		h.subs[userID] = make(map[chan struct{}]struct{})
	}
	h.subs[userID][stream] = struct{}{}
	h.mu.Unlock()
	cancel := func() {
		h.mu.Lock()
		delete(h.subs[userID], stream)
		if len(h.subs[userID]) == 0 {
			delete(h.subs, userID)
		}
		h.mu.Unlock()
	}
	return stream, cancel, true
}

// Publish wakes every stream of one account. A full buffer drops the signal;
// the client still refreshes on reconnect or on the next event.
func (h *Hub) Publish(userID int64) {
	h.mu.Lock()
	streams := make([]chan struct{}, 0, len(h.subs[userID]))
	for stream := range h.subs[userID] {
		streams = append(streams, stream)
	}
	h.mu.Unlock()
	for _, stream := range streams {
		select {
		case stream <- struct{}{}:
		default:
		}
	}
}

// Done closes on shutdown so long-lived handlers return before the server waits.
func (h *Hub) Done() <-chan struct{} { return h.done }

func (h *Hub) Close() {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed {
		return
	}
	h.closed = true
	close(h.done)
}
