//go:build windows || darwin

package main

import (
	"encoding/json"
	"flag"
	"os"
	"strings"

	"github.com/clashfx/core-engine/internal/ailock"
)

func runKillAIClientsCmd(args []string) error {
	fs := flag.NewFlagSet("kill-ai-clients", flag.ContinueOnError)
	ifLocked := fs.Bool("if-ai-lock-enabled", false, "only terminate AI clients when AI Proxy Lock is enabled in persisted state")
	dataDir := fs.String("data-dir", "", "optional explicit ClashFX app data directory")
	svcDataDir := fs.String("service-data-dir", "", "optional explicit ClashFX service data directory")
	if err := fs.Parse(args); err != nil {
		return err
	}

	opts := ailock.AILockDetectOptions{
		ExplicitDataDir: strings.TrimSpace(*dataDir),
		ServiceDataDir:  strings.TrimSpace(*svcDataDir),
	}

	var (
		enabled bool
		killed  int
		err     error
	)
	if *ifLocked {
		enabled, killed, err = ailock.TerminateRunningAIClientsIfEnabled(opts)
	} else {
		var cfgDirs []string
		enabled, cfgDirs = ailock.DetectAILockState(opts)
		if opts.ExplicitDataDir != "" && len(cfgDirs) == 0 {
			cfgDirs = []string{opts.ExplicitDataDir}
		}
		killed, err = ailock.TerminateRunningAIClientsWithDirs(cfgDirs)
	}
	if err != nil {
		return err
	}
	_ = json.NewEncoder(os.Stdout).Encode(map[string]any{
		"ok":              true,
		"ai_lock_enabled": enabled,
		"killed":          killed,
	})
	return nil
}
