//go:build linux

package transfer

import (
	"errors"
	"testing"
)

type fakeCloser struct {
	closed int
	fail   bool
}

func (f *fakeCloser) Close() error {
	f.closed++
	if f.fail {
		return errors.New("already gone")
	}
	return nil
}

func TestAddReleaseTracksReaders(t *testing.T) {
	hub := New()
	first := &fakeCloser{}
	second := &fakeCloser{}
	scope := ScopeFor(Share, "42")

	releaseFirst := hub.Add(scope, first)
	releaseSecond := hub.Add(scope, second)
	if active := hub.Active(scope); active != 2 {
		t.Fatalf("active = %d, want 2", active)
	}
	releaseFirst()
	releaseFirst() // releasing twice is harmless
	if active := hub.Active(scope); active != 1 {
		t.Fatalf("active = %d, want 1", active)
	}
	if first.closed != 0 {
		t.Fatalf("release must not close the handle: %d", first.closed)
	}
	releaseSecond()
	if active := hub.Active(scope); active != 0 {
		t.Fatalf("active = %d, want 0", active)
	}
	if second.closed != 0 {
		t.Fatalf("release must not close the handle: %d", second.closed)
	}
}

func TestDropCutsOneScopeOnly(t *testing.T) {
	hub := New()
	shareScope := ScopeFor(Share, "42")
	ownerScope := ScopeFor(Owner, "7")
	shared := &fakeCloser{}
	owned := &fakeCloser{}
	releaseShared := hub.Add(shareScope, shared)
	releaseOwner := hub.Add(ownerScope, owned)

	if cut := hub.Drop(shareScope); cut != 1 {
		t.Fatalf("cut = %d, want 1", cut)
	}
	if shared.closed != 1 {
		t.Fatalf("share reader closed %d times", shared.closed)
	}
	if owned.closed != 0 {
		t.Fatalf("owner reader must survive: %d", owned.closed)
	}
	if active := hub.Active(ownerScope); active != 1 {
		t.Fatalf("owner active = %d", active)
	}
	// The release of a dropped reader is still safe.
	releaseShared()
	releaseOwner()
	if active := hub.Active(ownerScope); active != 0 {
		t.Fatalf("owner active = %d", active)
	}
}

func TestDropFileMatchesEveryPointer(t *testing.T) {
	hub := New()
	fileID := "0123456789abcdef0123456789abcdef"
	share := &fakeCloser{}
	public := &fakeCloser{}
	other := &fakeCloser{}
	releaseShare := hub.Add(ScopeFor(Share, "42"), share)
	releasePublic := hub.Add(ScopeFor(Public, fileID), public)
	releaseOther := hub.Add(ScopeFor(Public, "ffffffffffffffffffffffffffffffff"), other)

	if cut := hub.DropFile(fileID); cut != 1 {
		t.Fatalf("cut = %d, want 1 (only the exact file)", cut)
	}
	if public.closed != 1 {
		t.Fatalf("public reader closed %d times", public.closed)
	}
	if share.closed != 0 || other.closed != 0 {
		t.Fatalf("unrelated readers were cut: share=%d other=%d", share.closed, other.closed)
	}
	releaseShare()
	releasePublic()
	releaseOther()
}

func TestDropReportsOnlySuccessfulCloses(t *testing.T) {
	hub := New()
	scope := ScopeFor(Owner, "1")
	releaseGood := hub.Add(scope, &fakeCloser{})
	releaseBad := hub.Add(scope, &fakeCloser{fail: true})
	if cut := hub.Drop(scope); cut != 1 {
		t.Fatalf("cut = %d, want 1", cut)
	}
	releaseGood()
	releaseBad()
}
