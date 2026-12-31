//go:build linux

// Package transfer tracks in-flight reads so a revocation can cut the right
// connections without touching unrelated downloads. Downloads register the open
// file handle under a scope; dropping the scope closes those handles, which
// makes the serving goroutine fail mid-copy and tear the connection down.
package transfer

import (
	"io"
	"strings"
	"sync"
)

// Scope names. A file is readable through several pointers at once, and a
// revocation must only break the pointer that was revoked.
const (
	Owner  = "owner"
	Public = "public"
	Share  = "share"
)

// ScopeFor builds the scope key for one kind of access.
func ScopeFor(kind, id string) string {
	return kind + ":" + id
}

// Hub tracks the readers of every scope.
type Hub struct {
	mu     sync.Mutex
	scopes map[string]map[int64]io.Closer
	limits map[limitKey]*rateBucket
	next   int64
}

func New() *Hub {
	return &Hub{
		scopes: make(map[string]map[int64]io.Closer),
		limits: make(map[limitKey]*rateBucket),
	}
}

// Add registers a closer under a scope and returns the matching release
// function. Releasing twice is harmless.
func (h *Hub) Add(scope string, closer io.Closer) func() {
	h.mu.Lock()
	h.next++
	id := h.next
	readers := h.scopes[scope]
	if readers == nil {
		readers = make(map[int64]io.Closer)
		h.scopes[scope] = readers
	}
	readers[id] = closer
	h.mu.Unlock()
	return func() {
		h.mu.Lock()
		defer h.mu.Unlock()
		if current := h.scopes[scope]; current != nil {
			delete(current, id)
			if len(current) == 0 {
				delete(h.scopes, scope)
			}
		}
	}
}

// Drop closes every reader of one scope. It reports how many were cut.
func (h *Hub) Drop(scope string) int {
	h.mu.Lock()
	readers := h.scopes[scope]
	delete(h.scopes, scope)
	h.mu.Unlock()
	return closeAll(readers)
}

// DropFile closes every reader of a file, whatever pointer it came through.
func (h *Hub) DropFile(fileID string) int {
	suffix := ":" + fileID
	h.mu.Lock()
	var cut []io.Closer
	for scope, readers := range h.scopes {
		if !strings.HasSuffix(scope, suffix) {
			continue
		}
		for _, closer := range readers {
			cut = append(cut, closer)
		}
		delete(h.scopes, scope)
	}
	h.mu.Unlock()
	closed := 0
	for _, closer := range cut {
		if closer.Close() == nil {
			closed++
		}
	}
	return closed
}

// Active reports how many readers a scope currently has.
func (h *Hub) Active(scope string) int {
	h.mu.Lock()
	defer h.mu.Unlock()
	return len(h.scopes[scope])
}

func closeAll(readers map[int64]io.Closer) int {
	closed := 0
	for _, closer := range readers {
		if closer.Close() == nil {
			closed++
		}
	}
	return closed
}
