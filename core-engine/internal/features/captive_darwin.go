//go:build darwin

package features

import (
	"bytes"
	"context"
	"flag"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"time"
)

const darwinCaptiveCmdTimeout = 4 * time.Second

func resolveDarwinCaptiveCmd(name, defaultAbs string) string {
	if dir := strings.TrimSpace(os.Getenv("CLASHFX_DARWIN_CMD_DIR")); dir != "" {
		return filepath.Join(dir, name)
	}
	return defaultAbs
}

func runDarwinScutil(stdin string) string {
	ctx, cancel := context.WithTimeout(context.Background(), darwinCaptiveCmdTimeout)
	defer cancel()
	bin := resolveDarwinCaptiveCmd("scutil", "/usr/sbin/scutil")
	cmd := exec.CommandContext(ctx, bin)
	cmd.Stdin = strings.NewReader(stdin)
	var out bytes.Buffer
	cmd.Stdout = &out
	if err := cmd.Run(); err != nil {
		return ""
	}
	return out.String()
}

// ParseDarwinCaptiveKeys extracts non-virtual interface names from `scutil`
// `list State:/Network/Interface/[^/]+/CaptiveNetwork` output.
func ParseDarwinCaptiveKeys(listOut string) []string {
	seen := map[string]bool{}
	var ifaces []string
	for _, rawLine := range strings.Split(listOut, "\n") {
		_, rhs, ok := strings.Cut(rawLine, "=")
		if !ok {
			continue
		}
		key := strings.TrimSpace(rhs)
		const prefix = "State:/Network/Interface/"
		const suffix = "/CaptiveNetwork"
		if !strings.HasPrefix(key, prefix) || !strings.HasSuffix(key, suffix) {
			continue
		}
		iface := strings.TrimSpace(key[len(prefix) : len(key)-len(suffix)])
		if iface == "" || strings.Contains(iface, "/") || isDarwinVirtualIf(iface) {
			continue
		}
		low := strings.ToLower(iface)
		if seen[low] {
			continue
		}
		seen[low] = true
		ifaces = append(ifaces, iface)
	}
	return ifaces
}

// ParseDarwinCaptiveNetworkDict parses a single `scutil` `show State:/Network/Interface/<if>/CaptiveNetwork`
// dictionary block into a CaptivePortalStatus.
func ParseDarwinCaptiveNetworkDict(iface, dictOut string) CaptivePortalStatus {
	st := CaptivePortalStatus{Interface: strings.TrimSpace(iface)}
	for _, rawLine := range strings.Split(dictOut, "\n") {
		line := strings.TrimSpace(rawLine)
		k, v, ok := strings.Cut(line, ":")
		if !ok {
			continue
		}
		key := strings.ToLower(strings.TrimSpace(k))
		val := strings.TrimSpace(v)
		switch key {
		case "stage":
			st.Stage = val
		case "waitingonui":
			st.WaitingOnUI = strings.EqualFold(val, "true") || strings.EqualFold(val, "yes") || val == "1"
		}
	}
	st.Active = IsActiveCaptiveStage(st.Stage, st.WaitingOnUI)
	return st
}

var runDarwinScutilFn = runDarwinScutil

// DetectCaptivePortal queries macOS SCDynamicStore via scutil to determine whether
// any active physical interface is currently in a Captive Network state.
func DetectCaptivePortal() CaptivePortalStatus {
	if strings.TrimSpace(os.Getenv("CLASHFX_DISABLE_OS_SYSPROXY")) == "1" {
		return CaptivePortalStatus{}
	}
	if flag.Lookup("test.v") != nil && strings.TrimSpace(os.Getenv("CLASHFX_DARWIN_CMD_DIR")) == "" {
		return CaptivePortalStatus{}
	}

	listOut := runDarwinScutilFn("list State:/Network/Interface/[^/]+/CaptiveNetwork\n")
	ifaces := ParseDarwinCaptiveKeys(listOut)
	if len(ifaces) == 0 {
		return CaptivePortalStatus{}
	}

	for _, iface := range ifaces {
		dictOut := runDarwinScutilFn("show State:/Network/Interface/" + iface + "/CaptiveNetwork\n")
		st := ParseDarwinCaptiveNetworkDict(iface, dictOut)
		if st.Active {
			return st
		}
	}
	return CaptivePortalStatus{}
}
