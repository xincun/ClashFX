package ailock

import (
	"os"
	"os/exec"
	"path/filepath"
	"reflect"
	"runtime"
	"testing"
	"time"

	"github.com/clashfx/core-engine/internal/profile"
)

func TestMatchAIProcessesAndDisplayNames(t *testing.T) {
	cfgDir := t.TempDir()
	rulesetDir := filepath.Join(cfgDir, profile.RulesetDirName)
	if err := os.MkdirAll(rulesetDir, 0700); err != nil {
		t.Fatal(err)
	}
	customRuleset := profile.DefaultAILockRulesetText() + "\nPROCESS-NAME,CustomAICLI\n"
	if err := os.WriteFile(filepath.Join(rulesetDir, profile.AILockRuleProviderName+".list"), []byte(customRuleset), 0600); err != nil {
		t.Fatal(err)
	}

	// macOS bundle + space-containing helper path + CLI + excluded ClashFX processes
	macMatcher := CompileProcessMatchers(cfgDir, "darwin")
	macProcs := []ProcessEntry{
		{PID: 1, Name: "launchd", ExePath: "/sbin/launchd"},
		{PID: 100, Name: "ClashFX", ExePath: "/Applications/ClashFX.app/Contents/MacOS/ClashFX"},
		{PID: 101, Name: "mihomo_core", ExePath: "/Library/Application Support/ClashFX/bin/mihomo_core"},
		{PID: 201, Name: "Antigravity", ExePath: "/Applications/Antigravity.app/Contents/MacOS/Antigravity"},
		{PID: 202, Name: "Antigravity Helper (Renderer)", ExePath: "/Applications/Antigravity.app/Contents/Frameworks/Antigravity Helper (Renderer).app/Contents/MacOS/Antigravity Helper (Renderer)"},
		{PID: 203, Name: "browser_crashpad_handler", ExePath: "/Applications/ChatGPT.app/Contents/Frameworks/Codex Framework.framework/Versions/155.0/Helpers/browser_crashpad_handler"},
		{PID: 204, Name: "claude", ExePath: "/Users/devtest/.local/bin/claude"},
		{PID: 205, Name: "CustomAICLI", ExePath: "/usr/local/bin/CustomAICLI"},
		{PID: 206, Name: "Safari", ExePath: "/Applications/Safari.app/Contents/MacOS/Safari"},
	}

	matchedMac, macNames := MatchAIProcesses(macProcs, macMatcher, 999999, "darwin")
	if len(matchedMac) != 5 {
		t.Fatalf("matchedMac count = %d (%+v), want 5", len(matchedMac), matchedMac)
	}
	wantMacNames := []string{"Antigravity", "ChatGPT", "CustomAICLI", "claude"}
	if !reflect.DeepEqual(macNames, wantMacNames) {
		t.Fatalf("macNames = %v, want %v", macNames, wantMacNames)
	}

	// Windows paths & helper dedup
	winMatcher := CompileProcessMatchers(cfgDir, "windows")
	winProcs := []ProcessEntry{
		{PID: 300, Name: "clashfx-ui.exe", ExePath: `C:\Program Files\ClashFX\clashfx-ui.exe`},
		{PID: 301, Name: "claude.exe", ExePath: `C:\Users\alice\AppData\Local\AnthropicClaude\app-1.0\claude.exe`},
		{PID: 302, Name: "Claude Helper.exe", ExePath: `C:\Users\alice\AppData\Local\AnthropicClaude\app-1.0\Claude Helper.exe`},
		{PID: 303, Name: "codex.exe", ExePath: `C:\Users\alice\.local\bin\codex.exe`},
		{PID: 304, Name: "browser_crashpad_handler.exe", ExePath: `C:\Program Files\WindowsApps\OpenAI.ChatGPT-Desktop_1.2025.1.0_x64__2p2nqsd0c76g0\app\browser_crashpad_handler.exe`},
		{PID: 305, Name: "notepad.exe", ExePath: `C:\Windows\System32\notepad.exe`},
	}

	matchedWin, winNames := MatchAIProcesses(winProcs, winMatcher, 999999, "windows")
	if len(matchedWin) != 4 {
		t.Fatalf("matchedWin count = %d (%+v), want 4", len(matchedWin), matchedWin)
	}
	wantWinNames := []string{"ChatGPT", "Claude", "codex"}
	if !reflect.DeepEqual(winNames, wantWinNames) {
		t.Fatalf("winNames = %v, want %v", winNames, wantWinNames)
	}
}

func TestTerminatePIDsIsolatedSubprocess(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("POSIX sleep subprocess test runs on non-Windows hosts")
	}
	cmd := exec.Command("sleep", "30")
	if err := cmd.Start(); err != nil {
		t.Fatalf("start sleep: %v", err)
	}
	pid := cmd.Process.Pid
	t.Cleanup(func() {
		if cmd.Process != nil {
			_ = cmd.Process.Kill()
		}
		_, _ = cmd.Process.Wait()
	})

	// Reap zombie asynchronously so kill(pid, 0) observes ESRCH once terminated.
	waitDone := make(chan error, 1)
	go func() {
		waitDone <- cmd.Wait()
	}()

	matcher := &ProcessMatcher{exactNames: []string{"sleep"}}
	matched, names := MatchAIProcesses([]ProcessEntry{{PID: pid, Name: "sleep", ExePath: "/bin/sleep"}}, matcher, os.Getpid(), runtime.GOOS)
	if len(matched) != 1 || len(names) != 1 || names[0] != "sleep" {
		t.Fatalf("unexpected match result: matched=%+v names=%v", matched, names)
	}

	killed := terminatePIDs([]int{matched[0].PID})
	if killed != 1 {
		t.Fatalf("terminatePIDs returned %d, want 1", killed)
	}

	select {
	case <-waitDone:
	case <-time.After(3 * time.Second):
		t.Fatal("timed out waiting for terminated subprocess to exit")
	}
}

func TestDetectAILockStateAndReadOnlyRuleset(t *testing.T) {
	// 1. Empty dir -> disabled
	emptyDir := t.TempDir()
	enabled, dirs := DetectAILockState(AILockDetectOptions{
		ExplicitDataDir: emptyDir,
		GoOS:            "darwin",
	})
	if enabled || len(dirs) != 0 {
		t.Fatalf("empty dir: got enabled=%v dirs=%v, want false []", enabled, dirs)
	}

	// 2. settings.json with claudeProxyLockEnabled=false -> disabled
	offDir := t.TempDir()
	if err := os.WriteFile(filepath.Join(offDir, "settings.json"), []byte(`{"claudeProxyLockEnabled":false}`), 0600); err != nil {
		t.Fatal(err)
	}
	enabled, dirs = DetectAILockState(AILockDetectOptions{
		ExplicitDataDir: offDir,
		GoOS:            "darwin",
	})
	if enabled || len(dirs) != 0 {
		t.Fatalf("disabled settings: got enabled=%v dirs=%v, want false []", enabled, dirs)
	}

	// 3. settings.json with claudeProxyLockEnabled=true + custom_config_dir + read-only fallback ruleset lookup
	onDir := t.TempDir()
	customCfg := t.TempDir()
	fallbackDir := filepath.Join(customCfg, profile.FallbackRulesetDirName)
	if err := os.MkdirAll(fallbackDir, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(
		filepath.Join(fallbackDir, profile.AILockRuleProviderName+".list"),
		[]byte("PROCESS-NAME,MyCustomAITool\n"),
		0600,
	); err != nil {
		t.Fatal(err)
	}
	settingsJSON := `{"claudeProxyLockEnabled":true,"claudeProxyLockTarget":"US-1","custom_config_dir":"` + filepath.ToSlash(customCfg) + `"}`
	if err := os.WriteFile(filepath.Join(onDir, "settings.json"), []byte(settingsJSON), 0600); err != nil {
		t.Fatal(err)
	}
	enabled, dirs = DetectAILockState(AILockDetectOptions{
		ExplicitDataDir: onDir,
		GoOS:            "darwin",
	})
	if !enabled || len(dirs) != 1 || filepath.Clean(dirs[0]) != filepath.Clean(customCfg) {
		t.Fatalf("enabled settings with custom dir: got enabled=%v dirs=%v, want true [%s]", enabled, dirs, customCfg)
	}

	matcher := CompileProcessMatchersForDirs(dirs, "darwin")
	if !matcher.Matches(ProcessEntry{PID: 500, Name: "MyCustomAITool", ExePath: "/usr/local/bin/MyCustomAITool"}) {
		t.Fatal("expected custom rule from fallback clashfx-rulesets/clashfx-ai-lock.list to match")
	}
	// Read-only lookup must NEVER create a ruleset/ directory inside user config dir.
	if _, err := os.Stat(filepath.Join(customCfg, profile.RulesetDirName)); !os.IsNotExist(err) {
		t.Fatalf("expected read-only CompileProcessMatchersForDirs not to create ruleset/, stat err=%v", err)
	}

	// 4. Persisted service ai-guard-state.json enabled=true triggers detection even when settings.json is absent.
	svcDataDir := t.TempDir()
	svcCfgDir := t.TempDir()
	guardJSON := `{"enabled":true,"config_dir":"` + filepath.ToSlash(svcCfgDir) + `"}`
	if err := os.WriteFile(filepath.Join(svcDataDir, "ai-guard-state.json"), []byte(guardJSON), 0600); err != nil {
		t.Fatal(err)
	}
	enabled, dirs = DetectAILockState(AILockDetectOptions{
		ExplicitDataDir: emptyDir,
		ServiceDataDir:  svcDataDir,
		GoOS:            "darwin",
	})
	if !enabled || len(dirs) != 1 || filepath.Clean(dirs[0]) != filepath.Clean(svcCfgDir) {
		t.Fatalf("service ai-guard-state enabled: got enabled=%v dirs=%v, want true [%s]", enabled, dirs, svcCfgDir)
	}

	// 5. Multi-user home scanning for both darwin and windows layouts
	homeA := t.TempDir()
	homeB := t.TempDir()
	macCfgB := filepath.Join(homeB, ".config", "clashfx")
	if err := os.MkdirAll(macCfgB, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(macCfgB, "settings.json"), []byte(`{"claudeProxyLockEnabled":true}`), 0600); err != nil {
		t.Fatal(err)
	}
	enabled, dirs = DetectAILockState(AILockDetectOptions{
		UserHomes: []string{homeA, homeB},
		GoOS:      "darwin",
	})
	if !enabled || len(dirs) != 1 || filepath.Clean(dirs[0]) != filepath.Clean(macCfgB) {
		t.Fatalf("darwin UserHomes scan: got enabled=%v dirs=%v, want true [%s]", enabled, dirs, macCfgB)
	}

	winCfgA := filepath.Join(homeA, "AppData", "Roaming", "ClashFX")
	if err := os.MkdirAll(winCfgA, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(winCfgA, "settings.json"), []byte(`{"claudeProxyLockEnabled":true}`), 0600); err != nil {
		t.Fatal(err)
	}
	enabled, dirs = DetectAILockState(AILockDetectOptions{
		UserHomes: []string{homeA, homeB},
		GoOS:      "windows",
	})
	if !enabled || len(dirs) != 1 || filepath.Clean(dirs[0]) != filepath.Clean(winCfgA) {
		t.Fatalf("windows UserHomes scan: got enabled=%v dirs=%v, want true [%s]", enabled, dirs, winCfgA)
	}
}

func TestTerminateRunningAIClientsIfEnabledHooked(t *testing.T) {
	origList := listOSProcessesFn
	origKill := terminatePIDsFn
	t.Cleanup(func() {
		listOSProcessesFn = origList
		terminatePIDsFn = origKill
	})

	listCalls := 0
	var killedPIDs []int
	listOSProcessesFn = func() ([]ProcessEntry, error) {
		listCalls++
		if listCalls == 1 {
			return []ProcessEntry{
				{PID: 100, Name: "clashfx-daemon", ExePath: "/Applications/ClashFX.app/Contents/MacOS/clashfx-daemon"},
				{PID: 201, Name: "claude", ExePath: "/Users/alice/.local/bin/claude"},
				{PID: 202, Name: "CustomReinstallAI", ExePath: "/opt/bin/CustomReinstallAI"},
				{PID: 203, Name: "Safari", ExePath: "/Applications/Safari.app/Contents/MacOS/Safari"},
			}, nil
		}
		// Second pass simulates an Electron helper respawned mid-teardown.
		return []ProcessEntry{
			{PID: 204, Name: "codex-app-server", ExePath: "/usr/local/bin/codex-app-server"},
			{PID: 203, Name: "Safari", ExePath: "/Applications/Safari.app/Contents/MacOS/Safari"},
		}, nil
	}
	terminatePIDsFn = func(pids []int) int {
		killedPIDs = append(killedPIDs, pids...)
		return len(pids)
	}

	// Case 1: AI Lock disabled -> must not enumerate or kill anything.
	offDir := t.TempDir()
	if err := os.WriteFile(filepath.Join(offDir, "settings.json"), []byte(`{"claudeProxyLockEnabled":false}`), 0600); err != nil {
		t.Fatal(err)
	}
	enabled, killed, err := TerminateRunningAIClientsIfEnabled(AILockDetectOptions{
		ExplicitDataDir: offDir,
	})
	if err != nil || enabled || killed != 0 || listCalls != 0 || len(killedPIDs) != 0 {
		t.Fatalf("disabled case: enabled=%v killed=%d err=%v listCalls=%d killedPIDs=%v", enabled, killed, err, listCalls, killedPIDs)
	}

	// Case 2: AI Lock enabled with custom clashfx-ai-lock.list -> kills matched PIDs + 2nd reap pass, skips ClashFX & Safari.
	onDir := t.TempDir()
	rulesetDir := filepath.Join(onDir, profile.RulesetDirName)
	if err := os.MkdirAll(rulesetDir, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(onDir, "settings.json"), []byte(`{"claudeProxyLockEnabled":true,"claudeProxyLockTarget":"Node1"}`), 0600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(rulesetDir, profile.AILockRuleProviderName+".list"), []byte("PROCESS-NAME,CustomReinstallAI\n"), 0600); err != nil {
		t.Fatal(err)
	}
	enabled, killed, err = TerminateRunningAIClientsIfEnabled(AILockDetectOptions{
		ExplicitDataDir: onDir,
	})
	if err != nil || !enabled || killed != 3 {
		t.Fatalf("enabled case: enabled=%v killed=%d err=%v", enabled, killed, err)
	}
	wantPIDs := []int{201, 202, 204}
	if !reflect.DeepEqual(killedPIDs, wantPIDs) {
		t.Fatalf("killedPIDs = %v, want %v", killedPIDs, wantPIDs)
	}
}
