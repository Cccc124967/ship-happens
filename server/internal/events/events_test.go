//go:build linux

package events

import "testing"

func TestPublishReachesSubscribersAndUnsubscribe(t *testing.T) {
	hub := New()
	alice, cancelAlice, ok := hub.Subscribe(1)
	if !ok {
		t.Fatal("subscribe failed")
	}
	bob, cancelBob, ok := hub.Subscribe(2)
	if !ok {
		t.Fatal("subscribe failed")
	}
	defer cancelBob()

	hub.Publish(1)
	select {
	case <-alice:
	default:
		t.Fatal("subscriber was not woken")
	}
	select {
	case <-bob:
		t.Fatal("other account received the event")
	default:
	}

	cancelAlice()
	hub.Publish(1)
	select {
	case <-alice:
		t.Fatal("cancelled stream still received an event")
	default:
	}
}

func TestStreamCapAndShutdown(t *testing.T) {
	hub := New()
	for i := 0; i < MaxStreams; i++ {
		if _, cancel, ok := hub.Subscribe(1); !ok {
			t.Fatalf("stream %d rejected", i)
		} else {
			defer cancel()
		}
	}
	if _, _, ok := hub.Subscribe(1); ok {
		t.Fatal("stream cap was not enforced")
	}
	hub.Close()
	select {
	case <-hub.Done():
	default:
		t.Fatal("done channel is not closed")
	}
	hub.Publish(1) // must not panic after shutdown
}
