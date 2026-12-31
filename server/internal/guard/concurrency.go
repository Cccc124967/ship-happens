package guard

import (
	"context"
	"database/sql"
	"sync"
)

// AcquireDownload counts active downloads and previews across sessions of an account.
// The caller defers release for the entire response, including Range responses.
func (g *Guard) AcquireDownload(userID int64) (func(), *Decision) {
	if userID <= 0 {
		return nil, &Decision{Status: 401, Code: "unauthenticated", Message: "authentication required"}
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	if g.downloads[userID] >= g.cfg.Transfer.DownloadConcurrency {
		return nil, &Decision{Status: 429, Code: "download_concurrency", Message: "download concurrency limit reached"}
	}
	g.downloads[userID]++
	var once sync.Once
	release := func() {
		once.Do(func() {
			g.mu.Lock()
			defer g.mu.Unlock()
			g.downloads[userID]--
			if g.downloads[userID] == 0 {
				delete(g.downloads, userID)
			}
		})
	}
	return release, nil
}

// CheckUpload must run in the same write transaction that inserts a new uploads row.
// Persistent upload rows count across PATCH requests and service restarts.
func (g *Guard) CheckUpload(ctx context.Context, tx *sql.Tx, userID int64) error {
	return CheckUpload(ctx, tx, userID, g.cfg.Transfer.UploadConcurrency, g.now().Add(-g.cfg.Transfer.IdleUploadTimeout.Duration).Unix())
}

// CheckUpload shares the transactional admission check with the upload service.
// activeAfter is the idle cutoff used by that service's clock.
func CheckUpload(ctx context.Context, tx *sql.Tx, userID int64, limit int, activeAfter int64) error {
	if userID <= 0 {
		return &Decision{Status: 401, Code: "unauthenticated", Message: "authentication required"}
	}
	var active int
	err := tx.QueryRowContext(ctx, "SELECT COUNT(*) FROM uploads WHERE owner_id=? AND last_active>?",
		userID, activeAfter).Scan(&active)
	if err != nil {
		return err
	}
	if active >= limit {
		return &Decision{Status: 429, Code: "upload_concurrency", Message: "upload concurrency limit reached"}
	}
	return nil
}
