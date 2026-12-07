package ailock

import (
	"encoding/json"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strings"
	"time"

	"github.com/clashfx/core-engine/internal/profile"
)

// ProcessEntry describes a running OS process inspected for AI Proxy Lock cleanup.
type ProcessEntry struct {
	PID     int
	Name    string
	ExePath string
}

// RunningAIClientsResult summarizes currently running protected AI client apps.
type RunningAIClientsResult struct {
	Names    []string `json:"names"`
	PIDCount int      `json:"pid_count"`
}

// ProcessMatcher evaluates whether an OS process matches protected AI client rules.
type ProcessMatcher struct {
	exactNames   []string
	exactPaths   []string
	nameRegexes  []*regexp.Regexp
	pathRegexes  []*regexp.Regexp
}

var (
	reOuterMacApp       = regexp.MustCompile(`(?i)/([^/]+)\.app/Contents/`)
	reWinStorePkg       = regexp.MustCompile(`(?i)[\\/]WindowsApps[\\/][^\\/]*(Claude|Anthropic|OpenAI|ChatGPT|Codex|Antigravity)[^\\/]*[\\/]`)
	reWinAppDirSegment  = regexp.MustCompile(`(?i)[\\/](AnthropicClaude|Claude|Codex|ChatGPT|Antigravity)[\\/]`)
	reTrailingHelperApp = regexp.MustCompile(`(?i)\s+helper(\s*\([^)]*\))?$`)

	clashfxOwnBinaries = map[string]bool{
		"clashfx":             true,
		"clashfx.exe":         true,
		"clashfx-ui":          true,
		"clashfx-ui.exe":      true,
		"clashfx-daemon":      true,
		"clashfx-daemon.exe":  true,
		"clashfx-service":     true,
		"clashfx-service.exe": true,
		"mihomo_core":         true,
		"mihomo_core.exe":     true,
	}

	listOSProcessesFn = listOSProcesses
	terminatePIDsFn   = terminatePIDs
)

func wildcardToRegexp(pattern string) (*regexp.Regexp, error) {
	var b strings.Builder
	b.WriteString("(?i)^")
	for _, r := range pattern {
		switch r {
		case '*':
			b.WriteString(".*")
		case '?':
			b.WriteString(".")
		default:
			b.WriteString(regexp.QuoteMeta(string(r)))
		}
	}
	b.WriteString("$")
	return regexp.Compile(b.String())
}

// CompileProcessMatchers builds a ProcessMatcher from the active clashfx-ai-lock
// ruleset on disk (if readable) combined with ClashFX's built-in AI client patterns.
func CompileProcessMatchers(cfgDir string, goos string) *ProcessMatcher {
	if strings.TrimSpace(cfgDir) == "" {
		return CompileProcessMatchersForDirs(nil, goos)
	}
	return CompileProcessMatchersForDirs([]string{cfgDir}, goos)
}

// CompileProcessMatchersForDirs builds a ProcessMatcher by combining ClashFX's
// built-in AI client patterns with custom process rules from clashfx-ai-lock.list
// across one or more config directories (read-only; never creates directories).
func CompileProcessMatchersForDirs(cfgDirs []string, goos string) *ProcessMatcher {
	m := &ProcessMatcher{}
	seenRules := map[string]bool{}

	addRule := func(tp, payload string) {
		tp = strings.ToUpper(strings.TrimSpace(tp))
		payload = strings.TrimSpace(payload)
		if tp == "" || payload == "" {
			return
		}
		key := tp + "," + payload
		if seenRules[key] {
			return
		}
		seenRules[key] = true

		switch tp {
		case "PROCESS-NAME":
			m.exactNames = append(m.exactNames, payload)
		case "PROCESS-PATH":
			m.exactPaths = append(m.exactPaths, payload)
		case "PROCESS-NAME-REGEX":
			if re, err := regexp.Compile(payload); err == nil {
				m.nameRegexes = append(m.nameRegexes, re)
			}
		case "PROCESS-PATH-REGEX":
			if re, err := regexp.Compile(payload); err == nil {
				m.pathRegexes = append(m.pathRegexes, re)
			}
		case "PROCESS-NAME-WILDCARD":
			if re, err := wildcardToRegexp(payload); err == nil {
				m.nameRegexes = append(m.nameRegexes, re)
			}
		case "PROCESS-PATH-WILDCARD":
			if re, err := wildcardToRegexp(payload); err == nil {
				m.pathRegexes = append(m.pathRegexes, re)
			}
		}
	}

	// Always include built-in matchers so detection works even before first ruleset write.
	addRule("PROCESS-NAME-REGEX", profile.AILockProcessNamePattern)
	switch goos {
	case "darwin":
		addRule("PROCESS-PATH-REGEX", profile.AILockDarwinPathPattern)
	case "windows":
		addRule("PROCESS-PATH-REGEX", profile.AILockWindowsPathPattern)
	}

	seenDirs := map[string]bool{}
	for _, rawDir := range cfgDirs {
		cfgDir := strings.TrimSpace(rawDir)
		if cfgDir == "" {
			continue
		}
		cleanDir := filepath.Clean(cfgDir)
		dirKey := cleanDir
		if goos == "windows" {
			dirKey = strings.ToLower(cleanDir)
		}
		if seenDirs[dirKey] {
			continue
		}
		seenDirs[dirKey] = true

		// Read-only lookup: prefer fallback clashfx-rulesets (used when legacy ruleset/ is unwritable),
		// then standard ruleset/. Never call MkdirAll/CreateTemp here because privileged installers
		// run as root/SYSTEM and must not create root-owned directories inside user profiles.
		candidates := []string{
			filepath.Join(cleanDir, profile.FallbackRulesetDirName, profile.AILockRuleProviderName+".list"),
			filepath.Join(cleanDir, profile.RulesetDirName, profile.AILockRuleProviderName+".list"),
		}
		for _, p := range candidates {
			raw, err := os.ReadFile(p)
			if err != nil {
				continue
			}
			if rules, pErr := profile.ParseAndValidateClassicalRulesetText(string(raw)); pErr == nil {
				for _, r := range rules {
					if tp, payload, ok := strings.Cut(r, ","); ok {
						addRule(tp, payload)
					}
				}
			}
			break
		}
	}

	return m
}

// Matches reports whether p matches any process rule in m.
func (m *ProcessMatcher) Matches(p ProcessEntry) bool {
	if m == nil {
		return false
	}
	name := strings.TrimSpace(p.Name)
	if name == "" && p.ExePath != "" {
		name = filepath.Base(p.ExePath)
	}
	exePath := strings.TrimSpace(p.ExePath)
	if exePath == "" {
		exePath = name
	}

	for _, want := range m.exactNames {
		if strings.EqualFold(name, want) {
			return true
		}
	}
	for _, want := range m.exactPaths {
		if strings.EqualFold(exePath, want) {
			return true
		}
	}
	if name != "" {
		for _, re := range m.nameRegexes {
			if re.MatchString(name) {
				return true
			}
		}
	}
	if exePath != "" {
		for _, re := range m.pathRegexes {
			if re.MatchString(exePath) {
				return true
			}
		}
	}
	return false
}

func isExcludedSystemOrOwnProcess(p ProcessEntry, selfPID int) bool {
	if p.PID <= 1 || (selfPID > 0 && p.PID == selfPID) {
		return true
	}
	if clashfxOwnBinaries[strings.ToLower(strings.TrimSpace(p.Name))] {
		return true
	}
	if p.ExePath != "" {
		base := strings.ToLower(strings.TrimSpace(filepath.Base(strings.ReplaceAll(p.ExePath, `\`, "/"))))
		if clashfxOwnBinaries[base] {
			return true
		}
	}
	return false
}

// DisplayNameForProcess derives a human-readable application name for UI prompts.
func DisplayNameForProcess(p ProcessEntry, goos string) string {
	switch goos {
	case "darwin":
		if m := reOuterMacApp.FindStringSubmatch(p.ExePath); len(m) >= 2 && strings.TrimSpace(m[1]) != "" {
			return strings.TrimSpace(m[1])
		}
	case "windows":
		if m := reWinStorePkg.FindStringSubmatch(p.ExePath); len(m) >= 2 {
			switch strings.ToLower(strings.TrimSpace(m[1])) {
			case "anthropic", "claude":
				return "Claude"
			case "openai", "chatgpt":
				return "ChatGPT"
			case "codex":
				return "Codex"
			case "antigravity":
				return "Antigravity"
			}
		}
		if m := reWinAppDirSegment.FindStringSubmatch(p.ExePath); len(m) >= 2 {
			seg := strings.TrimSpace(m[1])
			if strings.EqualFold(seg, "AnthropicClaude") {
				return "Claude"
			}
			return seg
		}
	}

	base := strings.TrimSpace(p.Name)
	if base == "" && p.ExePath != "" {
		base = filepath.Base(strings.ReplaceAll(p.ExePath, `\`, "/"))
	}
	if len(base) > 4 && strings.EqualFold(base[len(base)-4:], ".exe") {
		base = base[:len(base)-4]
	}
	base = strings.TrimSpace(reTrailingHelperApp.ReplaceAllString(base, ""))
	return base
}

// MatchAIProcesses filters running process entries against matcher and returns matched
// processes alongside sorted, case-insensitively deduplicated app display names.
func MatchAIProcesses(procs []ProcessEntry, matcher *ProcessMatcher, selfPID int, goos string) ([]ProcessEntry, []string) {
	if matcher == nil || len(procs) == 0 {
		return nil, []string{}
	}
	var matched []ProcessEntry
	seenNames := map[string]bool{}
	names := []string{}

	for _, p := range procs {
		if isExcludedSystemOrOwnProcess(p, selfPID) {
			continue
		}
		if !matcher.Matches(p) {
			continue
		}
		matched = append(matched, p)
		disp := DisplayNameForProcess(p, goos)
		if disp == "" {
			continue
		}
		key := strings.ToLower(disp)
		if !seenNames[key] {
			seenNames[key] = true
			names = append(names, disp)
		}
	}
	sort.Strings(names)
	return matched, names
}

// ListRunningAIClients inspects active OS processes and returns protected AI client names.
func ListRunningAIClients(cfgDir string) RunningAIClientsResult {
	procs, err := listOSProcessesFn()
	if err != nil {
		return RunningAIClientsResult{Names: []string{}}
	}
	matcher := CompileProcessMatchers(cfgDir, runtime.GOOS)
	matched, names := MatchAIProcesses(procs, matcher, os.Getpid(), runtime.GOOS)
	return RunningAIClientsResult{
		Names:    names,
		PIDCount: len(matched),
	}
}

// TerminateRunningAIClients terminates all currently running protected AI client processes
// matched by clashfx-ai-lock before TUN/system proxy teardown.
func TerminateRunningAIClients(cfgDir string) (int, error) {
	if strings.TrimSpace(cfgDir) == "" {
		return TerminateRunningAIClientsWithDirs(nil)
	}
	return TerminateRunningAIClientsWithDirs([]string{cfgDir})
}

// TerminateRunningAIClientsWithDirs terminates all currently running protected AI client
// processes matched by built-in rules plus clashfx-ai-lock.list under any dir in cfgDirs.
func TerminateRunningAIClientsWithDirs(cfgDirs []string) (int, error) {
	matcher := CompileProcessMatchersForDirs(cfgDirs, runtime.GOOS)
	return terminateRunningAIClientsWithMatcher(matcher)
}

func terminateRunningAIClientsWithMatcher(matcher *ProcessMatcher) (int, error) {
	procs, err := listOSProcessesFn()
	if err != nil {
		return 0, err
	}
	matched, _ := MatchAIProcesses(procs, matcher, os.Getpid(), runtime.GOOS)
	if len(matched) == 0 {
		return 0, nil
	}
	pids := make([]int, 0, len(matched))
	for _, p := range matched {
		pids = append(pids, p.PID)
	}
	killed := terminatePIDsFn(pids)

	// Reap any child helpers respawned mid-teardown on Windows/Electron before TUN stops.
	time.Sleep(120 * time.Millisecond)
	if retryProcs, rErr := listOSProcessesFn(); rErr == nil {
		retryMatched, _ := MatchAIProcesses(retryProcs, matcher, os.Getpid(), runtime.GOOS)
		if len(retryMatched) > 0 {
			secondPassPIDs := make([]int, 0, len(retryMatched))
			for _, p := range retryMatched {
				secondPassPIDs = append(secondPassPIDs, p.PID)
			}
			killed += terminatePIDsFn(secondPassPIDs)
		}
	}
	return killed, nil
}

// AILockDetectOptions controls where DetectAILockState inspects persisted AI Lock state.
// When ExplicitDataDir is non-empty, only ExplicitDataDir (plus ServiceDataDir if explicitly set)
// is inspected, avoiding scanning real host user profiles during isolated tests.
type AILockDetectOptions struct {
	ExplicitDataDir string
	ServiceDataDir  string
	GoOS            string
	UserHomes       []string
}

type persistedAIGuardSnippet struct {
	Enabled   bool   `json:"enabled"`
	ConfigDir string `json:"config_dir"`
}

type persistedSettingsSnippet struct {
	AILockEnabled   bool   `json:"claudeProxyLockEnabled"`
	CustomConfigDir string `json:"custom_config_dir"`
}

func defaultMachineServiceDataDir(goos string) string {
	switch goos {
	case "windows":
		if pd := strings.TrimSpace(os.Getenv("ProgramData")); pd != "" {
			return filepath.Join(pd, "ClashFX")
		}
	case "darwin":
		return "/Library/Application Support/ClashFX"
	}
	return ""
}

func collectCandidateAppDataDirs(opts AILockDetectOptions, goos string) []string {
	var raw []string
	if explicit := strings.TrimSpace(opts.ExplicitDataDir); explicit != "" {
		return []string{filepath.Clean(explicit)}
	}
	if len(opts.UserHomes) > 0 {
		for _, h := range opts.UserHomes {
			h = strings.TrimSpace(h)
			if h == "" {
				continue
			}
			if goos == "windows" {
				raw = append(raw, filepath.Join(h, "AppData", "Roaming", "ClashFX"))
			} else {
				raw = append(raw, filepath.Join(h, ".config", "clashfx"))
			}
		}
	} else {
		if def, err := profile.DefaultAppDataDir(); err == nil && strings.TrimSpace(def) != "" {
			raw = append(raw, def)
		}
		switch goos {
		case "darwin":
			if entries, err := os.ReadDir("/Users"); err == nil {
				for _, ent := range entries {
					if !ent.IsDir() {
						continue
					}
					name := ent.Name()
					if strings.HasPrefix(name, ".") || strings.EqualFold(name, "Shared") {
						continue
					}
					raw = append(raw, filepath.Join("/Users", name, ".config", "clashfx"))
				}
			}
		case "windows":
			sysDrive := strings.TrimSpace(os.Getenv("SystemDrive"))
			if sysDrive == "" {
				sysDrive = "C:"
			}
			usersDir := filepath.Join(sysDrive+`\`, "Users")
			if entries, err := os.ReadDir(usersDir); err == nil {
				for _, ent := range entries {
					if !ent.IsDir() {
						continue
					}
					low := strings.ToLower(ent.Name())
					if low == "public" || low == "default" || low == "default user" || low == "all users" {
						continue
					}
					raw = append(raw, filepath.Join(usersDir, ent.Name(), "AppData", "Roaming", "ClashFX"))
				}
			}
		}
	}

	seen := map[string]bool{}
	out := make([]string, 0, len(raw))
	for _, d := range raw {
		d = strings.TrimSpace(d)
		if d == "" {
			continue
		}
		clean := filepath.Clean(d)
		key := clean
		if goos == "windows" {
			key = strings.ToLower(clean)
		}
		if seen[key] {
			continue
		}
		seen[key] = true
		out = append(out, clean)
	}
	return out
}

// DetectAILockState inspects persisted ClashFX service AI Guard state (ai-guard-state.json)
// and user settings (settings.json) to determine whether AI Proxy Lock is currently enabled,
// returning all active config directories whose clashfx-ai-lock.list rules should be honored.
func DetectAILockState(opts AILockDetectOptions) (bool, []string) {
	goos := strings.TrimSpace(opts.GoOS)
	if goos == "" {
		goos = runtime.GOOS
	}

	enabled := false
	seenCfgDirs := map[string]bool{}
	var cfgDirs []string
	addCfgDir := func(dir string) {
		dir = strings.TrimSpace(dir)
		if dir == "" {
			return
		}
		clean := filepath.Clean(dir)
		key := clean
		if goos == "windows" {
			key = strings.ToLower(clean)
		}
		if seenCfgDirs[key] {
			return
		}
		seenCfgDirs[key] = true
		cfgDirs = append(cfgDirs, clean)
	}

	// 1. Check privileged service persisted AI Guard state (ai-guard-state.json).
	svcDataDir := strings.TrimSpace(opts.ServiceDataDir)
	if svcDataDir == "" && strings.TrimSpace(opts.ExplicitDataDir) == "" && len(opts.UserHomes) == 0 {
		svcDataDir = defaultMachineServiceDataDir(goos)
	}
	if svcDataDir != "" {
		if raw, err := os.ReadFile(filepath.Join(svcDataDir, "ai-guard-state.json")); err == nil {
			var guard persistedAIGuardSnippet
			if json.Unmarshal(raw, &guard) == nil && guard.Enabled {
				enabled = true
				addCfgDir(guard.ConfigDir)
			}
		}
	}

	// 2. Check user settings.json files across relevant profiles.
	for _, appDataDir := range collectCandidateAppDataDirs(opts, goos) {
		raw, err := os.ReadFile(filepath.Join(appDataDir, "settings.json"))
		if err != nil {
			continue
		}
		var st persistedSettingsSnippet
		if json.Unmarshal(raw, &st) != nil {
			continue
		}
		if st.AILockEnabled {
			enabled = true
			if custom := strings.TrimSpace(st.CustomConfigDir); custom != "" {
				addCfgDir(custom)
			} else {
				addCfgDir(appDataDir)
			}
		}
	}

	sort.Strings(cfgDirs)
	return enabled, cfgDirs
}

// TerminateRunningAIClientsIfEnabled checks whether AI Proxy Lock is enabled in persisted
// service/user state, and if so terminates all matching running protected AI client processes.
// When AI Lock is not enabled, it returns (false, 0, nil) without inspecting or stopping processes.
func TerminateRunningAIClientsIfEnabled(opts AILockDetectOptions) (bool, int, error) {
	enabled, cfgDirs := DetectAILockState(opts)
	if !enabled {
		return false, 0, nil
	}
	killed, err := TerminateRunningAIClientsWithDirs(cfgDirs)
	return true, killed, err
}
