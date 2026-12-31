package store

import (
	"context"
	"database/sql"
	"os"
	"path/filepath"
	"testing"
)

func TestOpenMigrateRestartAndConnections(t *testing.T) {
	ctx := context.Background()
	directory := t.TempDir()
	db, err := Open(ctx, directory)
	if err != nil {
		t.Fatal(err)
	}
	if err = db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("INSERT INTO users(username,username_key,pw_hash,quota_bytes,created_at) VALUES('Alice','ALICE','hash',100,1)")
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if err = db.Close(); err != nil {
		t.Fatal(err)
	}
	db, err = Open(ctx, directory)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	var count, version int
	if err = db.Reader().QueryRow("SELECT COUNT(*) FROM users").Scan(&count); err != nil || count != 1 {
		t.Fatalf("persisted count %d: %v", count, err)
	}
	if err = db.Reader().QueryRow("PRAGMA user_version").Scan(&version); err != nil || version != 13 {
		t.Fatalf("version %d: %v", version, err)
	}
	var connections []*sql.Conn
	for i := 0; i < 4; i++ {
		connection, err := db.Reader().Conn(ctx)
		if err != nil {
			t.Fatal(err)
		}
		connections = append(connections, connection)
		defer connection.Close()
	}
	for _, connection := range connections {
		for pragma, want := range map[string]string{"foreign_keys": "1", "journal_mode": "wal", "busy_timeout": "5000", "synchronous": "1", "query_only": "1"} {
			var value string
			if err := connection.QueryRowContext(ctx, "PRAGMA "+pragma).Scan(&value); err != nil || value != want {
				t.Fatalf("%s=%s, want %s: %v", pragma, value, want, err)
			}
		}
	}
	for _, connection := range connections {
		connection.Close()
	}
	if _, err = db.Reader().Exec("DELETE FROM users"); err == nil {
		t.Fatal("reader accepted a write")
	}
	info, err := os.Stat(filepath.Join(directory, "transit.db"))
	if err != nil || info.Mode().Perm() != 0600 {
		t.Fatalf("database mode: %v, %v", info, err)
	}
}

func TestTransactionsAndCascade(t *testing.T) {
	ctx := context.Background()
	db, err := Open(ctx, t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	err = db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec(`INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,created_at) VALUES(1,'Alice','ALICE','hash',100,1);
   INSERT INTO sessions(token_hash,id,user_id,created_at,expires_at) VALUES(x'01','session',1,1,100);
   INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES('file',1,'file',1,x'01','text/plain',1,1);
   INSERT INTO public_posts(file_id, published_at) VALUES('file',1);
   INSERT INTO shares(token,file_id,created_at,expires_at) VALUES('token','file',1,100);
   INSERT INTO share_unlocks VALUES(1,1,1);
   INSERT INTO file_media VALUES('file','{"kind":"audio"}',1);`)
		return err
	})
	if err != nil {
		t.Fatal(err)
	}
	err = db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.Exec("UPDATE users SET used_bytes=99 WHERE id=1"); err != nil {
			return err
		}
		_, err := tx.Exec("INSERT INTO public_posts(file_id, published_at) VALUES('missing',1)")
		return err
	})
	if err == nil {
		t.Fatal("foreign key accepted")
	}
	var used int
	if err = db.Reader().QueryRow("SELECT used_bytes FROM users WHERE id=1").Scan(&used); err != nil || used != 0 {
		t.Fatalf("rollback used=%d: %v", used, err)
	}
	if err = db.Write(ctx, func(tx *sql.Tx) error { _, err := tx.Exec("DELETE FROM users"); return err }); err != nil {
		t.Fatal(err)
	}
	for _, table := range []string{"users", "sessions", "files", "file_media", "public_posts", "shares", "share_unlocks"} {
		var count int
		if err = db.Reader().QueryRow("SELECT COUNT(*) FROM " + table).Scan(&count); err != nil || count != 0 {
			t.Fatalf("%s count=%d: %v", table, count, err)
		}
	}
}

func TestMigrationRollbackAndFutureVersion(t *testing.T) {
	ctx := context.Background()
	directory := t.TempDir()
	original := initialSchema
	initialSchema = "CREATE TABLE users(id INTEGER); invalid SQL;"
	_, err := Open(ctx, directory)
	initialSchema = original
	if err == nil {
		t.Fatal("invalid migration succeeded")
	}
	db, err := Open(ctx, directory)
	if err != nil {
		t.Fatalf("failed migration was not rolled back: %v", err)
	}
	err = db.Write(ctx, func(tx *sql.Tx) error { _, err := tx.Exec("PRAGMA user_version=99"); return err })
	if err != nil {
		t.Fatal(err)
	}
	db.Close()
	if db, err := Open(ctx, directory); err == nil {
		db.Close()
		t.Fatal("future schema accepted")
	}
}

func TestUpgradeV4KeepsFilesAndPartialUploadsAtRoot(t *testing.T) {
	ctx := context.Background()
	dir := t.TempDir()
	previous, err := sql.Open("sqlite", filepath.Join(dir, "transit.db"))
	if err != nil {
		t.Fatal(err)
	}
	for _, statement := range []string{initialSchema, uploadRetention, clipboardSchema, preferencesSchema,
		"INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,used_bytes,created_at) VALUES(1,'owner','OWNER','hash',100,11,1)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES('file',1,'old.txt',5,zeroblob(32),'text/plain',1,1)",
		"INSERT INTO uploads(id,owner_id,name,declared_size,received,created_at,last_active) VALUES('part',1,'partial.txt',6,3,1,1)",
	} {
		if _, err := previous.ExecContext(ctx, statement); err != nil {
			previous.Close()
			t.Fatal(err)
		}
	}
	if err := previous.Close(); err != nil {
		t.Fatal(err)
	}
	db, err := Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	var folder sql.NullString
	var size, offset int
	if err := db.Reader().QueryRow("SELECT size, folder_id FROM files WHERE id='file'").Scan(&size, &folder); err != nil || size != 5 || folder.Valid {
		t.Fatalf("old file migrated incorrectly: size=%d folder=%v error=%v", size, folder, err)
	}
	if err := db.Reader().QueryRow("SELECT received, folder_id FROM uploads WHERE id='part'").Scan(&offset, &folder); err != nil || offset != 3 || folder.Valid {
		t.Fatalf("partial upload migrated incorrectly: offset=%d folder=%v error=%v", offset, folder, err)
	}
}

func TestUpgradeV5AddsFileMedia(t *testing.T) {
	ctx := context.Background()
	dir := t.TempDir()
	previous, err := sql.Open("sqlite", filepath.Join(dir, "transit.db"))
	if err != nil {
		t.Fatal(err)
	}
	for _, statement := range []string{initialSchema, uploadRetention, clipboardSchema, preferencesSchema, folderSchema,
		"INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,used_bytes,created_at) VALUES(1,'owner','OWNER','hash',100,5,1)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES('file',1,'song.flac',5,zeroblob(32),'audio/flac',1,1)",
	} {
		if _, err := previous.ExecContext(ctx, statement); err != nil {
			previous.Close()
			t.Fatal(err)
		}
	}
	if err := previous.Close(); err != nil {
		t.Fatal(err)
	}
	db, err := Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec(`INSERT INTO file_media(file_id,payload,probed_at) VALUES('file','{"kind":"audio"}',1)`)
		return err
	}); err != nil {
		t.Fatalf("insert file_media after v5->v6 upgrade: %v", err)
	}
	var version int
	if err := db.Reader().QueryRow("PRAGMA user_version").Scan(&version); err != nil || version != 13 {
		t.Fatalf("version=%d err=%v", version, err)
	}
}

func TestUpgradeV6BackfillsStatsAndAdminColumns(t *testing.T) {
	ctx := context.Background()
	dir := t.TempDir()
	previous, err := sql.Open("sqlite", filepath.Join(dir, "transit.db"))
	if err != nil {
		t.Fatal(err)
	}
	for _, statement := range []string{
		initialSchema, uploadRetention, clipboardSchema, preferencesSchema, folderSchema, fileMediaSchema,
		"INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,used_bytes,created_at) VALUES(1,'alice','ALICE','hash',1000,300,100)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES('f1',1,'a.bin',100,zeroblob(32),'application/octet-stream',101,101)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES('f2',1,'b.bin',200,zeroblob(32),'application/octet-stream',102,102)",
		"INSERT INTO transfers(at,user_id,ip,ip_key,kind,file_id,file_name,declared,actual,duration_ms,result) VALUES(105,1,'127.0.0.1','127.0.0.1','download','f1','a.bin',100,100,5,'done')",
		"INSERT INTO transfers(at,user_id,ip,ip_key,kind,file_id,file_name,declared,actual,duration_ms,result) VALUES(106,1,'127.0.0.1','127.0.0.1','preview','f2','b.bin',200,50,5,'done')",
		"INSERT INTO onetime_codes(code_hash,kind,created_at,expires_at) VALUES(x'01020304','invite',100,200)",
		"INSERT INTO root_audit(at,action,target,reason,result) VALUES(100,'user.quota','alice','init','done')",
	} {
		if _, err := previous.ExecContext(ctx, statement); err != nil {
			previous.Close()
			t.Fatal(err)
		}
	}
	if err := previous.Close(); err != nil {
		t.Fatal(err)
	}
	db, err := Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()

	var (
		role                                   string
		upCount, upBytes, downCount, downBytes int64
	)
	if err := db.Reader().QueryRow("SELECT role, upload_count, upload_bytes, download_count, download_bytes FROM users WHERE id=1").
		Scan(&role, &upCount, &upBytes, &downCount, &downBytes); err != nil {
		t.Fatal(err)
	}
	if role != "user" || upCount != 2 || upBytes != 300 || downCount != 1 || downBytes != 150 {
		t.Fatalf("backfill mismatch: role=%q up=%d/%d down=%d/%d", role, upCount, upBytes, downCount, downBytes)
	}
	var codeID, actor string
	if err := db.Reader().QueryRow("SELECT id FROM onetime_codes LIMIT 1").Scan(&codeID); err != nil || len(codeID) != 32 {
		t.Fatalf("onetime_codes.id = %q err=%v", codeID, err)
	}
	if err := db.Reader().QueryRow("SELECT actor FROM root_audit LIMIT 1").Scan(&actor); err != nil || actor != "root" {
		t.Fatalf("root_audit.actor = %q err=%v", actor, err)
	}
}

func TestUpgradeV7BackfillsFileKind(t *testing.T) {
	ctx := context.Background()
	dir := t.TempDir()
	previous, err := sql.Open("sqlite", filepath.Join(dir, "transit.db"))
	if err != nil {
		t.Fatal(err)
	}
	for _, statement := range []string{
		initialSchema, uploadRetention, clipboardSchema, preferencesSchema, folderSchema, fileMediaSchema, statsAndAdminSchema,
		"INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,created_at) VALUES(1,'alice','ALICE','hash',1000,1)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES('f1',1,'report.docx',10,zeroblob(32),'application/zip',1,1)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES('f2',1,'CMakeLists.txt',10,zeroblob(32),'text/plain; charset=utf-8',1,1)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES('f3',1,'song.flac',10,zeroblob(32),'application/octet-stream',1,1)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES('f4',1,'bracket.prt',10,zeroblob(32),'application/octet-stream',1,1)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES('f5',1,'installer.exe',10,zeroblob(32),'image/png',1,1)",
	} {
		if _, err := previous.ExecContext(ctx, statement); err != nil {
			previous.Close()
			t.Fatal(err)
		}
	}
	if err := previous.Close(); err != nil {
		t.Fatal(err)
	}
	db, err := Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()

	for id, want := range map[string]string{
		"f1": "document",
		"f2": "code",
		"f3": "audio",
		"f4": "model",
		"f5": "executable",
	} {
		var got string
		if err := db.Reader().QueryRow("SELECT kind FROM files WHERE id = ?", id).Scan(&got); err != nil || got != want {
			t.Fatalf("file %s kind = %q (err=%v), want %q", id, got, err, want)
		}
	}
}

func TestUpgradeV8AddsLoginDaysAndRateLimits(t *testing.T) {
	ctx := context.Background()
	dir := t.TempDir()
	previous, err := sql.Open("sqlite", filepath.Join(dir, "transit.db"))
	if err != nil {
		t.Fatal(err)
	}
	for _, statement := range []string{
		initialSchema, uploadRetention, clipboardSchema, preferencesSchema, folderSchema, fileMediaSchema, statsAndAdminSchema, fileKindSchema,
		"INSERT INTO users(id,username,username_key,pw_hash,status,quota_bytes,created_at,last_login) VALUES(1,'alice','ALICE','hash','frozen',1000,1700000000,1700086400)",
		"INSERT INTO transfers(at,user_id,ip,ip_key,kind,actual,duration_ms,result) VALUES(1700000000,1,'127.0.0.1','127.0.0.1','download',10,1,'done')",
		"INSERT INTO transfers(at,user_id,ip,ip_key,kind,actual,duration_ms,result) VALUES(1700086400,1,'127.0.0.1','127.0.0.1','download',20,1,'done')",
	} {
		if _, err := previous.ExecContext(ctx, statement); err != nil {
			previous.Close()
			t.Fatal(err)
		}
	}
	if err := previous.Close(); err != nil {
		t.Fatal(err)
	}
	db, err := Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()

	var (
		lockKind, lastDay string
		loginDays         int64
		upLim, downLim    int64
	)
	if err := db.Reader().QueryRow("SELECT lock_kind, login_days, last_login_day, upload_limit_bps, download_limit_bps FROM users WHERE id=1").
		Scan(&lockKind, &loginDays, &lastDay, &upLim, &downLim); err != nil {
		t.Fatal(err)
	}
	if lockKind != "frozen" || loginDays != 2 || lastDay != "2023-11-15" || upLim != 0 || downLim != 0 {
		t.Fatalf("unexpected v9 backfill: lock=%q days=%d lastDay=%q lim=%d/%d", lockKind, loginDays, lastDay, upLim, downLim)
	}
}

func TestUpgradeV9BackfillsFileRisk(t *testing.T) {
	ctx := context.Background()
	dir := t.TempDir()
	previous, err := sql.Open("sqlite", filepath.Join(dir, "transit.db"))
	if err != nil {
		t.Fatal(err)
	}
	for _, statement := range []string{
		initialSchema, uploadRetention, clipboardSchema, preferencesSchema, folderSchema, fileMediaSchema, statsAndAdminSchema, fileKindSchema, loginDaysBanRateLimitSchema,
		"INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,created_at) VALUES(1,'alice','ALICE','hash',1000,1)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,kind,created_at,updated_at) VALUES('f1',1,'fake.png',10,zeroblob(32),'text/plain; charset=utf-8','image',1,1)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,kind,created_at,updated_at) VALUES('f2',1,'invoice.pdf.exe',10,zeroblob(32),'application/octet-stream','executable',1,1)",
	} {
		if _, err := previous.ExecContext(ctx, statement); err != nil {
			previous.Close()
			t.Fatal(err)
		}
	}
	if err := previous.Close(); err != nil {
		t.Fatal(err)
	}
	db, err := Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()

	var kind, risk string
	if err := db.Reader().QueryRow("SELECT kind, risk FROM files WHERE id='f1'").Scan(&kind, &risk); err != nil || kind != "text" || risk != "mismatch" {
		t.Fatalf("f1 = kind=%q risk=%q err=%v", kind, risk, err)
	}
	if err := db.Reader().QueryRow("SELECT kind, risk FROM files WHERE id='f2'").Scan(&kind, &risk); err != nil || kind != "executable" || risk != "double_ext" {
		t.Fatalf("f2 = kind=%q risk=%q err=%v", kind, risk, err)
	}
}

func TestUpgradeV10AddsPublicAnonymous(t *testing.T) {
	ctx := context.Background()
	dir := t.TempDir()
	previous, err := sql.Open("sqlite", filepath.Join(dir, "transit.db"))
	if err != nil {
		t.Fatal(err)
	}
	for _, statement := range []string{
		initialSchema, uploadRetention, clipboardSchema, preferencesSchema, folderSchema,
		fileMediaSchema, statsAndAdminSchema, fileKindSchema, loginDaysBanRateLimitSchema, fileRiskSchema,
		"INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,created_at) VALUES(1,'alice','ALICE','hash',1000,1)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,kind,risk,created_at,updated_at) VALUES('f1',1,'pic.png',10,zeroblob(32),'image/png','image','',1,1)",
		"INSERT INTO public_posts(file_id,published_at) VALUES('f1',12345)",
	} {
		if _, err := previous.ExecContext(ctx, statement); err != nil {
			previous.Close()
			t.Fatal(err)
		}
	}
	if err := previous.Close(); err != nil {
		t.Fatal(err)
	}
	db, err := Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()

	var version, anon int
	if err := db.Reader().QueryRow("PRAGMA user_version").Scan(&version); err != nil || version != 13 {
		t.Fatalf("version=%d err=%v", version, err)
	}
	if err := db.Reader().QueryRow("SELECT anonymous FROM public_posts WHERE file_id='f1'").Scan(&anon); err != nil || anon != 0 {
		t.Fatalf("existing public_post anonymous=%d err=%v", anon, err)
	}
}

func TestUpgradeV11AddsCodeRevocation(t *testing.T) {
	ctx := context.Background()
	dir := t.TempDir()
	previous, err := sql.Open("sqlite", filepath.Join(dir, "transit.db"))
	if err != nil {
		t.Fatal(err)
	}
	for _, statement := range []string{
		initialSchema, uploadRetention, clipboardSchema, preferencesSchema, folderSchema,
		fileMediaSchema, statsAndAdminSchema, fileKindSchema, loginDaysBanRateLimitSchema,
		fileRiskSchema, publicAnonymousSchema,
		"INSERT INTO onetime_codes(id,code_hash,kind,created_at,expires_at) VALUES('00000000000000000000000000000001',x'010203','invite',100,200)",
	} {
		if _, err := previous.ExecContext(ctx, statement); err != nil {
			previous.Close()
			t.Fatal(err)
		}
	}
	if err := previous.Close(); err != nil {
		t.Fatal(err)
	}
	db, err := Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()

	var version int
	if err := db.Reader().QueryRow("PRAGMA user_version").Scan(&version); err != nil || version != 13 {
		t.Fatalf("version=%d err=%v", version, err)
	}
	var revokedAt sql.NullInt64
	if err := db.Reader().QueryRow("SELECT revoked_at FROM onetime_codes WHERE id='00000000000000000000000000000001'").Scan(&revokedAt); err != nil || revokedAt.Valid {
		t.Fatalf("revoked_at=%v err=%v", revokedAt, err)
	}
}

func TestUpgradeV12AddsUploadRetentionAndClipExpiry(t *testing.T) {
	ctx := context.Background()
	dir := t.TempDir()
	previous, err := sql.Open("sqlite", filepath.Join(dir, "transit.db"))
	if err != nil {
		t.Fatal(err)
	}
	for _, statement := range []string{
		initialSchema, uploadRetention, clipboardSchema, preferencesSchema, folderSchema,
		fileMediaSchema, statsAndAdminSchema, fileKindSchema, loginDaysBanRateLimitSchema,
		fileRiskSchema, publicAnonymousSchema, codeRevocationSchema,
		"INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,created_at) VALUES(1,'alice','ALICE','hash',1000,1)",
		"INSERT INTO files(id,owner_id,name,size,sha256,content_type,kind,risk,created_at,updated_at) VALUES('f1',1,'old.txt',5,zeroblob(32),'text/plain','text','',1,1)",
		"INSERT INTO clipboard_entries(id,owner_id,content,created_at) VALUES('c1',1,'legacy clip',1)",
	} {
		if _, err := previous.ExecContext(ctx, statement); err != nil {
			previous.Close()
			t.Fatal(err)
		}
	}
	if err := previous.Close(); err != nil {
		t.Fatal(err)
	}
	db, err := Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()

	var version int
	if err := db.Reader().QueryRow("PRAGMA user_version").Scan(&version); err != nil || version != 13 {
		t.Fatalf("version=%d err=%v", version, err)
	}
	var ret, exp sql.NullInt64
	if err := db.Reader().QueryRow("SELECT upload_retention_seconds FROM files WHERE id='f1'").Scan(&ret); err != nil || ret.Valid {
		t.Fatalf("legacy file upload_retention_seconds must remain NULL, got %v err=%v", ret, err)
	}
	if err := db.Reader().QueryRow("SELECT expires_at FROM clipboard_entries WHERE id='c1'").Scan(&exp); err != nil || exp.Valid {
		t.Fatalf("legacy clip expires_at must remain NULL, got %v err=%v", exp, err)
	}
}
