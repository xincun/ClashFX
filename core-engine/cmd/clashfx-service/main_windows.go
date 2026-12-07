//go:build windows

package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"syscall"
	"time"

	"github.com/clashfx/core-engine/internal/service"
	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/svc"
	"golang.org/x/sys/windows/svc/mgr"
)

type clashFXWinService struct {
	runner *service.Runner
}

func (s *clashFXWinService) Execute(_ []string, requests <-chan svc.ChangeRequest, changes chan<- svc.Status) (bool, uint32) {
	const accepted = svc.AcceptStop | svc.AcceptShutdown | svc.AcceptPowerEvent
	const (
		pbtApmResumeSuspend = 0x0007
		pbtApmResumeAuto    = 0x0012
	)
	changes <- svc.Status{State: svc.StartPending}

	s.runner.InitPrivilegedService("")
	ln, err := service.ListenSecurePipe()
	if err != nil {
		_ = s.runner.ShutdownService()
		return false, 1
	}
	defer ln.Close()
	defer func() { _ = s.runner.ShutdownService() }()

	go acceptLoop(ln, s.runner)
	changes <- svc.Status{State: svc.Running, Accepts: accepted}

	for req := range requests {
		switch req.Cmd {
		case svc.Interrogate:
			changes <- req.CurrentStatus
		case svc.PowerEvent:
			if req.EventType == pbtApmResumeAuto || req.EventType == pbtApmResumeSuspend {
				s.runner.HandlePowerResume()
			}
		case svc.Stop, svc.Shutdown:
			changes <- svc.Status{State: svc.StopPending}
			_ = ln.Close()
			_ = s.runner.ShutdownService()
			return false, 0
		}
	}
	return false, 0
}

func acceptLoop(ln net.Listener, runner *service.Runner) {
	for {
		conn, err := ln.Accept()
		if err != nil {
			if errors.Is(err, net.ErrClosed) {
				return
			}
			continue
		}
		go func(c net.Conn) {
			defer c.Close()
			_ = c.SetDeadline(time.Now().Add(20 * time.Second))
			if err := service.VerifyPipePeer(c, runner.TrustedDir()); err != nil {
				_ = json.NewEncoder(c).Encode(service.Response{OK: false, Message: err.Error()})
				return
			}
			var req service.Request
			if err := json.NewDecoder(c).Decode(&req); err != nil {
				_ = json.NewEncoder(c).Encode(service.Response{OK: false, Message: err.Error()})
				return
			}
			if req.Action == "upgrade_core" {
				_ = c.SetDeadline(time.Now().Add(125 * time.Second))
			}
			resp := runner.Handle(req)
			_ = json.NewEncoder(c).Encode(resp)
		}(conn)
	}
}

var windowsFirewallBinaries = []string{
	"mihomo_core.exe",
	"clashfx-daemon.exe",
	"clashfx-service.exe",
	"clashfx-ui.exe",
}

func netshExePath() string {
	if sysRoot := os.Getenv("SystemRoot"); sysRoot != "" {
		cand := filepath.Join(sysRoot, "System32", "netsh.exe")
		if _, err := os.Stat(cand); err == nil {
			return cand
		}
	}
	return "netsh.exe"
}

func runNetshHidden(args ...string) error {
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, netshExePath(), args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{
		HideWindow:    true,
		CreationFlags: 0x08000000, // CREATE_NO_WINDOW
	}
	return cmd.Run()
}

func ensureWindowsFirewallRules(trustedDir string) {
	for _, binName := range windowsFirewallBinaries {
		prog := filepath.Join(trustedDir, binName)
		if _, err := os.Stat(prog); err != nil {
			continue
		}
		baseName := "ClashFX - " + binName
		for _, suffix := range []string{"", " (In)", " (Out)"} {
			_ = runNetshHidden("advfirewall", "firewall", "delete", "rule", "name="+baseName+suffix)
		}
		for _, spec := range []struct {
			suffix string
			dir    string
		}{
			{" (In)", "in"},
			{" (Out)", "out"},
		} {
			if err := runNetshHidden(
				"advfirewall", "firewall", "add", "rule",
				"name="+baseName+spec.suffix,
				"dir="+spec.dir,
				"action=allow",
				"program="+prog,
				"enable=yes",
				"profile=any",
			); err != nil {
				fmt.Fprintf(os.Stderr, "[clashfx-service] firewall add rule %s%s warning: %v\n", baseName, spec.suffix, err)
			}
		}
	}
}

func removeWindowsFirewallRules() {
	for _, binName := range windowsFirewallBinaries {
		baseName := "ClashFX - " + binName
		for _, suffix := range []string{"", " (In)", " (Out)"} {
			_ = runNetshHidden("advfirewall", "firewall", "delete", "rule", "name="+baseName+suffix)
		}
	}
}

func resolveTrustedDir() (string, error) {
	exe, err := os.Executable()
	if err != nil {
		return "", err
	}
	if resolved, err := filepath.EvalSymlinks(exe); err == nil {
		exe = resolved
	}
	return filepath.Dir(exe), nil
}

func winRenameWithRetry(src, dst string) error {
	var err error
	for i := 0; i < 6; i++ {
		err = os.Rename(src, dst)
		if err == nil {
			return nil
		}
		time.Sleep(120 * time.Millisecond)
	}
	return err
}

// reconcileBundledWindowsCore promotes mihomo_core.bundled.exe staged by the installer
// unless the already-installed mihomo_core.exe is strictly newer (online upgrade) and same arch.
// Uses backup-and-swap so transient AV/Defender locks never delete the only working core binary.
func reconcileBundledWindowsCore(trustedDir string) error {
	bundledPath := filepath.Join(trustedDir, "mihomo_core.bundled.exe")
	if _, err := os.Stat(bundledPath); os.IsNotExist(err) {
		return nil
	} else if err != nil {
		return err
	}

	corePath := filepath.Join(trustedDir, "mihomo_core.exe")
	if service.ShouldPreserveInstalledCore(bundledPath, corePath) {
		_ = os.Remove(bundledPath)
		return nil
	}

	var backupPath string
	if _, err := os.Stat(corePath); err == nil {
		backupPath = corePath + ".install.bak"
		_ = os.Remove(backupPath)
		if err := winRenameWithRetry(corePath, backupPath); err != nil {
			return fmt.Errorf("backup previous mihomo_core.exe: %w", err)
		}
	}
	if err := winRenameWithRetry(bundledPath, corePath); err != nil {
		if backupPath != "" {
			_ = winRenameWithRetry(backupPath, corePath)
		}
		return fmt.Errorf("promote bundled mihomo_core.exe: %w", err)
	}
	if backupPath != "" {
		_ = os.Remove(backupPath)
	}
	return nil
}

func installAndStartService() error {
	exe, err := os.Executable()
	if err != nil {
		return err
	}
	if resolved, err := filepath.EvalSymlinks(exe); err == nil {
		exe = resolved
	}
	trustedDir := filepath.Dir(exe)
	// Always ensure mihomo_core.bundled.exe is reconciled even if SCM registration fails
	// (e.g. ERROR_SERVICE_MARKED_FOR_DELETE), so local unprivileged mode still has mihomo_core.exe.
	reconciled := false
	defer func() {
		if !reconciled {
			_ = reconcileBundledWindowsCore(trustedDir)
		}
	}()

	m, err := mgr.Connect()
	if err != nil {
		return fmt.Errorf("connect SCM (run as Administrator): %w", err)
	}
	defer m.Disconnect()

	cfg := mgr.Config{
		ServiceType:  windows.SERVICE_WIN32_OWN_PROCESS,
		StartType:    mgr.StartAutomatic,
		DisplayName:  "ClashFX Privileged Tunnel Service",
		Description:  "Manages ClashFX Mihomo TUN adapter lifecycle without daily UAC prompts.",
		Dependencies: []string{"BFE"},
	}
	s, err := m.OpenService(service.ServiceName)
	if err == nil {
		defer s.Close()
		stopAndWait(s, 8*time.Second)
		if existingCfg, cfgErr := s.Config(); cfgErr == nil {
			cfg = existingCfg
		}
		if cfg.ServiceType == 0 {
			cfg.ServiceType = windows.SERVICE_WIN32_OWN_PROCESS
		}
		cfg.StartType = mgr.StartAutomatic
		// UpdateConfig passes BinaryPathName verbatim to ChangeServiceConfig; quote explicitly (CWE-428).
		cfg.BinaryPathName = syscall.EscapeArg(exe)
		cfg.DisplayName = "ClashFX Privileged Tunnel Service"
		cfg.Description = "Manages ClashFX Mihomo TUN adapter lifecycle without daily UAC prompts."
		cfg.Dependencies = []string{"BFE"}
		if err := s.UpdateConfig(cfg); err != nil {
			return fmt.Errorf("update service config: %w", err)
		}
	} else {
		s, err = m.CreateService(service.ServiceName, exe, cfg)
		if err != nil {
			return fmt.Errorf("create service: %w", err)
		}
		defer s.Close()
		_ = s.SetRecoveryActions([]mgr.RecoveryAction{
			{Type: mgr.ServiceRestart, Delay: 3 * time.Second},
			{Type: mgr.ServiceRestart, Delay: 5 * time.Second},
			{Type: mgr.NoAction},
		}, 86400)
	}
	if err := reconcileBundledWindowsCore(trustedDir); err != nil {
		return err
	}
	reconciled = true
	ensureWindowsFirewallRules(trustedDir)
	if err := s.Start(); err != nil {
		st, qErr := s.Query()
		if qErr != nil || (st.State != svc.Running && st.State != svc.StartPending) {
			return fmt.Errorf("start service: %w", err)
		}
	}
	deadline := time.Now().Add(8 * time.Second)
	var lastState svc.State
	for time.Now().Before(deadline) {
		st, qErr := s.Query()
		if qErr == nil {
			lastState = st.State
			if st.State == svc.Running {
				return nil
			}
			if st.State == svc.Stopped {
				return fmt.Errorf("service stopped unexpectedly during startup (win32_exit=%d, svc_exit=%d)", st.Win32ExitCode, st.ServiceSpecificExitCode)
			}
		}
		time.Sleep(100 * time.Millisecond)
	}
	return fmt.Errorf("service did not reach Running state within 8s (last_state=%d)", lastState)
}

func uninstallService() error {
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	_, _ = service.Call(ctx, service.Request{Action: "disarm_ai_guard"})
	_, _ = service.Call(ctx, service.Request{Action: "stop_core"})
	cancel()
	service.ClearPersistedServiceState("")

	removeWindowsFirewallRules()

	m, err := mgr.Connect()
	if err != nil {
		return fmt.Errorf("connect SCM (run as Administrator): %w", err)
	}
	defer m.Disconnect()
	s, err := m.OpenService(service.ServiceName)
	if err != nil {
		return nil // Already uninstalled
	}
	defer s.Close()
	stopAndWait(s, 8*time.Second)
	return s.Delete()
}

func controlService(start bool) error {
	m, err := mgr.Connect()
	if err != nil {
		return err
	}
	defer m.Disconnect()
	s, err := m.OpenService(service.ServiceName)
	if err != nil {
		return err
	}
	defer s.Close()
	if start {
		return s.Start()
	}
	stopAndWait(s, 8*time.Second)
	return nil
}

func stopAndWait(s *mgr.Service, timeout time.Duration) {
	_, _ = s.Control(svc.Stop)
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		st, err := s.Query()
		if err != nil || st.State == svc.Stopped {
			return
		}
		time.Sleep(150 * time.Millisecond)
	}
}

func main() {
	isSvc, err := svc.IsWindowsService()
	if err == nil && isSvc {
		dir, err := resolveTrustedDir()
		if err != nil {
			os.Exit(1)
		}
		if err := svc.Run(service.ServiceName, &clashFXWinService{runner: service.NewRunner(dir)}); err != nil {
			os.Exit(1)
		}
		return
	}

	cmd := "status"
	var args []string
	if len(os.Args) > 1 {
		cmd = os.Args[1]
		args = os.Args[2:]
	}
	switch cmd {
	case "install":
		err = installAndStartService()
	case "uninstall":
		err = uninstallService()
	case "start":
		err = controlService(true)
	case "stop":
		err = controlService(false)
	case "status":
		ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		var resp service.Response
		resp, err = service.Call(ctx, service.Request{Action: "status"})
		if err == nil {
			_ = json.NewEncoder(os.Stdout).Encode(resp)
		}
	case "console":
		var dir string
		dir, err = resolveTrustedDir()
		if err == nil {
			var ln net.Listener
			ln, err = service.ListenSecurePipe()
			if err == nil {
				runner := service.NewRunner(dir)
				runner.InitPrivilegedService("")
				go acceptLoop(ln, runner)
				sigCh := make(chan os.Signal, 1)
				signal.Notify(sigCh, syscall.SIGINT, syscall.SIGTERM)
				<-sigCh
				_ = ln.Close()
				_ = runner.ShutdownService()
			}
		}
	case "kill-ai-clients":
		err = runKillAIClientsCmd(args)
	case "version":
		fmt.Println("clashfx-service 1.0")
	default:
		err = fmt.Errorf("usage: %s [install|uninstall|start|stop|status|kill-ai-clients|console|version]", filepath.Base(os.Args[0]))
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
