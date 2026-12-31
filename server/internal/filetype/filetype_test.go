package filetype

import "testing"

func TestClassifyMatchesDesktopRules(t *testing.T) {
	for _, tc := range []struct {
		name, mime, want string
	}{
		{"song.flac", "audio/flac", Audio},
		{"legacy.flac", "application/octet-stream", Audio},
		{"clip.mov", "video/quicktime", Video},
		{"clip.mkv", "application/octet-stream", Video},
		{"photo.heic", "image/heic", Image},
		{"vector.svg", "text/xml; charset=utf-8", Image},
		{"report.docx", "application/zip", Document},
		{"bundle.zip", "application/zip", Archive},
		{"part.3mf", "application/zip", Model},
		{"bracket.prt", "application/octet-stream", Model},
		{"notes.md", "text/plain; charset=utf-8", Text},
		{"main.go", "text/plain; charset=utf-8", Code},
		{"CMakeLists.txt", "text/plain; charset=utf-8", Code},
		{"README", "text/plain; charset=utf-8", Text},
		{"manual.pdf", "application/pdf", PDF},
		{"setup.exe", "application/octet-stream", Executable},
		{"setup.exe", "image/png", Executable},
		{"font.woff2", "application/octet-stream", Font},
		{"blob.bin", "application/octet-stream", Other},
		// Note: "ts" in videoExts vs codeExts! Check what happens for app.ts vs movie.ts:
		{"app.ts", "text/plain; charset=utf-8", Code},
	} {
		if got := Classify(tc.name, tc.mime); got != tc.want {
			t.Fatalf("Classify(%q, %q) = %q, want %q", tc.name, tc.mime, got, tc.want)
		}
	}
}

func TestParseKinds(t *testing.T) {
	got, err := ParseKinds("video, image, video")
	if err != nil || len(got) != 2 || got[0] != "image" || got[1] != "video" {
		t.Fatalf("ParseKinds = %v, %v", got, err)
	}
	if _, err := ParseKinds("image,bogus"); err == nil {
		t.Fatal("expected error for bogus kind")
	}
}

func TestClassifyWithRisk(t *testing.T) {
	for _, tc := range []struct {
		name, mime, wantKind, wantRisk string
	}{
		// Cross-platform executables disguised under safe extensions -> spoofed
		{"avatar.png", "application/vnd.microsoft.portable-executable", Executable, RiskSpoofed},
		{"report.pdf", "application/x-elf", Executable, RiskSpoofed},
		{"movie.mp4", "application/x-mach-binary", Executable, RiskSpoofed},
		{"notes.txt", "application/x-ms-shortcut", Executable, RiskSpoofed},
		// Legitimate executables (including extensionless Unix binary) -> no risk
		{"setup.exe", "application/vnd.microsoft.portable-executable", Executable, RiskNone},
		{"transit", "application/x-elf", Executable, RiskNone},
		{"tool.dylib", "application/x-mach-binary", Executable, RiskNone},
		// Double extension decoys -> double_ext
		{"invoice.pdf.exe", "application/vnd.microsoft.portable-executable", Executable, RiskDoubleExt},
		{"photo.jpg.lnk", "application/x-ms-shortcut", Executable, RiskDoubleExt},
		{"salary.xlsx.bat", "text/plain; charset=utf-8", Code, RiskDoubleExt},
		// Strong-magic mismatches -> fake label stripped + mismatch
		{"fake.png", "text/html; charset=utf-8", Code, RiskMismatch},
		{"fake.png", "text/x-shellscript", Code, RiskMismatch},
		{"fake.jpg", "application/octet-stream", Other, RiskMismatch},
		{"fake.pdf", "text/plain; charset=utf-8", Text, RiskMismatch},
		{"fake.mp4", "application/zip", Archive, RiskMismatch},
		// Legitimate containers and scripts -> zero false positives
		{"report.docx", "application/zip", Document, RiskNone},
		{"part.3mf", "application/zip", Model, RiskNone},
		{"deploy.sh", "text/x-shellscript", Code, RiskNone},
		{"pic.png", "image/png", Image, RiskNone},
	} {
		gotKind, gotRisk := ClassifyWithRisk(tc.name, tc.mime)
		if gotKind != tc.wantKind || gotRisk != tc.wantRisk {
			t.Fatalf("ClassifyWithRisk(%q, %q) = (%q, %q), want (%q, %q)",
				tc.name, tc.mime, gotKind, gotRisk, tc.wantKind, tc.wantRisk)
		}
	}
}
