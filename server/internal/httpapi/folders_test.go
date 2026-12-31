package httpapi

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"

	"transit/internal/files"
	"transit/internal/folders"
	"transit/internal/upload"
)

func TestFolderTreeKeepsResumableUploadsInTheirDirectory(t *testing.T) {
	f := newIntegrationFixture(t)
	urlJSON := func(method, path string, value any, want int) *httptest.ResponseRecorder {
		t.Helper()
		payload, err := json.Marshal(value)
		if err != nil {
			t.Fatal(err)
		}
		w := f.call(method, path, string(payload))
		requireStatus(t, w, want)
		return w
	}
	create := func(paths [][]string) []folders.Folder {
		t.Helper()
		r := urlJSON("POST", "/api/v1/folders", map[string]any{"paths": paths}, 200)
		var result struct{ Items []folders.Folder }
		if err := json.Unmarshal(r.Body.Bytes(), &result); err != nil {
			t.Fatal(err)
		}
		if len(result.Items) != len(paths) {
			t.Fatal("folder result does not match request")
		}
		return result.Items
	}
	paths := [][]string{{"项目资料", "图片"}, {"项目资料", "空目录"}, {"另一份"}}
	items := create(paths)
	retry := create(paths)
	for i, item := range items {
		if item.ID != retry[i].ID {
			t.Fatal("repeating a directory import produced a duplicate directory")
		}
	}
	nested := items[0]
	listFolders := func(query string) folders.Page {
		t.Helper()
		w := f.call("GET", "/api/v1/folders"+query, "")
		requireStatus(t, w, 200)
		var page folders.Page
		if err := json.Unmarshal(w.Body.Bytes(), &page); err != nil {
			t.Fatal(err)
		}
		return page
	}
	root := listFolders("?limit=1")
	if len(root.Items) != 1 || root.NextCursor == nil {
		t.Fatalf("root page = %+v", root)
	}
	next := listFolders("?limit=1&cursor=" + url.QueryEscape(*root.NextCursor))
	if len(next.Items) != 1 || next.Items[0].ID == root.Items[0].ID || next.NextCursor != nil {
		t.Fatalf("next page = %+v", next)
	}
	page := listFolders("?parent_id=" + nested.ParentID)
	if len(page.Items) != 2 || len(page.Breadcrumbs) != 1 || page.Breadcrumbs[0].Name != "项目资料" {
		t.Fatalf("parent page = %+v", page)
	}
	inside := listFolders("?parent_id=" + nested.ID)
	if len(inside.Items) != 0 || len(inside.Breadcrumbs) != 2 || inside.Breadcrumbs[1].Name != "图片" {
		t.Fatalf("child page = %+v", inside)
	}
	requireStatus(t, f.call("GET", "/api/v1/folders?parent_id="+nested.ID+"&cursor="+url.QueryEscape(*root.NextCursor), ""), 400)

	begin := func(folder string) upload.Upload {
		t.Helper()
		r := urlJSON("POST", "/api/v1/uploads", upload.CreateRequest{Name: "同名.txt", Size: 5, FolderID: folder}, 201)
		var item upload.Upload
		if err := json.Unmarshal(r.Body.Bytes(), &item); err != nil {
			t.Fatal(err)
		}
		return item
	}
	first := begin(nested.ID)
	if first.FolderID != nested.ID {
		t.Fatal("upload reservation did not keep its folder")
	}
	requireStatus(t, f.call("PATCH", "/api/v1/uploads/"+first.ID, "he"), 204)
	head := f.call("HEAD", "/api/v1/uploads/"+first.ID, "")
	requireStatus(t, head, 200)
	if head.Header().Get("Upload-Offset") != "2" {
		t.Fatal("partial upload lost its offset")
	}
	r := httptest.NewRequest("PATCH", "https://transit.example.com/api/v1/uploads/"+first.ID, strings.NewReader("llo"))
	r.RemoteAddr = "127.0.0.1:12345"
	r.Header.Set("Authorization", "Bearer "+f.login.Token)
	r.Header.Set("Upload-Offset", "2")
	w := httptest.NewRecorder()
	f.handler.ServeHTTP(w, r)
	requireStatus(t, w, 204)
	second := begin(nested.ID)
	requireStatus(t, f.call("PATCH", "/api/v1/uploads/"+second.ID, "other"), 204)
	old := begin("")
	requireStatus(t, f.call("PATCH", "/api/v1/uploads/"+old.ID, "loose"), 204)

	listFiles := func(query string) ([]files.File, string) {
		t.Helper()
		w := f.call("GET", "/api/v1/files"+query, "")
		requireStatus(t, w, 200)
		var result struct {
			Items []files.File `json:"items"`
			Next  string       `json:"next_cursor"`
		}
		if err := json.Unmarshal(w.Body.Bytes(), &result); err != nil {
			t.Fatal(err)
		}
		return result.Items, result.Next
	}
	rootFiles, _ := listFiles("?folder_id=root")
	if len(rootFiles) != 1 || rootFiles[0].ID != old.ID || rootFiles[0].FolderID != "" {
		t.Fatalf("root files = %+v", rootFiles)
	}
	subFiles, cursor := listFiles("?folder_id=" + nested.ID + "&sort=type&limit=1")
	if len(subFiles) != 1 || subFiles[0].FolderID != nested.ID || cursor == "" {
		t.Fatalf("folder files = %+v, %q", subFiles, cursor)
	}
	remaining, end := listFiles("?folder_id=" + nested.ID + "&sort=type&limit=1&cursor=" + url.QueryEscape(cursor))
	if len(remaining) != 1 || end != "" || remaining[0].ID == subFiles[0].ID {
		t.Fatalf("folder next page = %+v, %q", remaining, end)
	}
	requireStatus(t, f.call("GET", "/api/v1/files?folder_id=root&sort=type&cursor="+url.QueryEscape(cursor), ""), 400)
	all, _ := listFiles("")
	if len(all) != 3 {
		t.Fatal("older clients lost their account-wide listing")
	}
	for id, want := range map[string]string{first.ID: "hello", second.ID: "other"} {
		download := f.call("GET", "/api/v1/files/"+id+"/content", "")
		requireStatus(t, download, 200)
		if download.Body.String() != want {
			t.Fatal("same-named uploads did not preserve their bytes")
		}
	}

	// Folder IDs do not grant access to another account's tree or upload target.
	ctx := context.Background()
	invite, err := f.accounts.NewInvite(ctx, time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	password := "other-password-123"
	if _, err := f.accounts.Register(ctx, "other-user", password, invite); err != nil {
		t.Fatal(err)
	}
	login, err := f.accounts.Login(ctx, "other-user", password, "")
	if err != nil {
		t.Fatal(err)
	}
	other := *f
	other.login = login
	requireStatus(t, other.call("GET", "/api/v1/folders?parent_id="+nested.ID, ""), http.StatusNotFound)
	requireStatus(t, other.call("POST", "/api/v1/folders", `{"parent_id":"`+nested.ID+`","paths":[["hidden"]]}`), http.StatusNotFound)
	requireStatus(t, other.call("GET", "/api/v1/files?folder_id="+nested.ID, ""), http.StatusNotFound)
	requireStatus(t, other.call("POST", "/api/v1/uploads", `{"name":"sample.txt","size":5,"folder_id":"`+nested.ID+`"}`), http.StatusNotFound)

	for _, name := range []string{"..", "a/b", "a\\b", "\u0000"} {
		urlJSON("POST", "/api/v1/folders", map[string]any{"paths": [][]string{{"no side effects"}, {name}}}, 400)
	}
	if page := listFolders(""); len(page.Items) != 2 {
		t.Fatalf("invalid request changed the tree: %+v", page)
	}
	urlJSON("DELETE", "/api/v1/account", map[string]string{"confirmation": "delete my account", "password": "test-password-123"}, 204)
	var count int
	if err := f.db.Reader().QueryRow("SELECT count(*) FROM folders WHERE owner_id=?", f.login.User.ID).Scan(&count); err != nil || count != 0 {
		t.Fatalf("account deletion left directories: count=%d error=%v", count, err)
	}
}
