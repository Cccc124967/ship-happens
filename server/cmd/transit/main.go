package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"net"
	"net/http"
	"os"
	"os/signal"
	"strings"
	"sync"
	"syscall"
	"time"

	"transit/internal/admin"
	"transit/internal/auth"
	"transit/internal/clipboard"
	"transit/internal/config"
	"transit/internal/events"
	"transit/internal/files"
	"transit/internal/folders"
	"transit/internal/guard"
	"transit/internal/httpapi"
	"transit/internal/maintenance"
	"transit/internal/media"
	"transit/internal/notices"
	"transit/internal/preview"
	"transit/internal/sharing"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/thumbs"
	"transit/internal/transfer"
	"transit/internal/upload"
)

func main() {
	if len(os.Args) > 1 && os.Args[1] == "healthcheck" {
		path := config.DefaultPath
		for index := 2; index < len(os.Args); index++ {
			arg := os.Args[index]
			switch {
			case arg == "-config" && index+1 < len(os.Args):
				path = os.Args[index+1]
				index++
			case strings.HasPrefix(arg, "-config="):
				path = strings.TrimPrefix(arg, "-config=")
			}
		}
		if err := healthcheck(path); err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		return
	}
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

// healthcheck probes the loopback health endpoint; it backs the container
// HEALTHCHECK because the image has no shell.
func healthcheck(path string) error {
	cfg, err := config.Load(path)
	if err != nil {
		return err
	}
	host, port, err := net.SplitHostPort(cfg.Bind)
	if err != nil {
		return err
	}
	if host == "" || host == "0.0.0.0" || host == "::" {
		host = "127.0.0.1"
	}
	client := &http.Client{Timeout: 3 * time.Second}
	response, err := client.Get("http://" + net.JoinHostPort(host, port) + "/healthz")
	if err != nil {
		return err
	}
	defer response.Body.Close()
	if response.StatusCode != http.StatusOK {
		return fmt.Errorf("healthz returned %s", response.Status)
	}
	return nil
}

func run() error {
	path := flag.String("config", config.DefaultPath, "path to the TOML configuration file")
	check := flag.Bool("check-config", false, "validate configuration and exit")
	flag.Parse()
	cfg, err := config.Load(*path)
	if err != nil || *check {
		return err
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	db, err := store.Open(ctx, cfg.DataDir)
	if err != nil {
		return err
	}
	defer db.Close()

	accounts, err := auth.New(db, cfg)
	if err != nil {
		return err
	}

	disk, err := storage.New(cfg.DataDir)
	if err != nil {
		return err
	}
	uploads := upload.New(cfg, db, disk)
	library := files.New(cfg, db, disk)
	previews, err := preview.New(cfg, cfg.DataDir)
	if err != nil {
		return err
	}
	protection := guard.New(cfg, db)

	hub := events.New()
	streaming := transfer.New()
	housekeeping := maintenance.New(cfg, db, disk).WithEvents(hub)
	control := admin.New(cfg, db, accounts, housekeeping).WithRuntime(disk, streaming, hub, uploads)
	server := &http.Server{
		Addr: cfg.Bind,
		Handler: httpapi.New(cfg, httpapi.Deps{
			Accounts:   accounts,
			Protection: protection,
			Uploads:    uploads,
			Files:      library,
			Folders:    folders.New(db),
			Public:     sharing.NewPublic(cfg, db, disk),
			Shares:     sharing.New(cfg, db, disk),
			Preview:    previews,
			Streaming:  streaming,
			Notices:    notices.New(db),
			Clipboard:  clipboard.New(db),
			Thumbs:     thumbs.New(disk),
			Media:      media.New(db, disk),
			Admin:      control,
			Events:     hub,
		}),
		ReadHeaderTimeout: 10 * time.Second,
		IdleTimeout:       90 * time.Second,
	}

	// The control socket must stop before the database closes underneath it.
	controlCtx, stopControl := context.WithCancel(ctx)
	var running sync.WaitGroup
	defer func() {
		stopControl()
		running.Wait()
	}()

	httpErr := make(chan error, 1)
	running.Add(1)
	go func() {
		defer running.Done()
		httpErr <- server.ListenAndServe()
	}()

	controlErr := make(chan error, 1)
	running.Add(1)
	go func() {
		defer running.Done()
		controlErr <- control.Listen(controlCtx)
	}()

	// Housekeeping and lightweight vitals sampling run alongside the control
	// socket so they stop cleanly before the database closes.
	running.Add(1)
	go func() {
		defer running.Done()
		housekeeping.Run(controlCtx)
	}()

	running.Add(1)
	go func() {
		defer running.Done()
		control.RunMetrics(controlCtx)
	}()

	var runErr error
	select {
	case runErr = <-httpErr:
		if errors.Is(runErr, http.ErrServerClosed) {
			runErr = nil
		}
	case runErr = <-controlErr:
	case <-ctx.Done():
	}

	// Long-lived event streams must end before Shutdown waits for handlers.
	hub.Close()
	shutdown, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	if err := server.Shutdown(shutdown); err != nil {
		server.Close()
		if runErr == nil {
			runErr = err
		}
	}
	return runErr
}
