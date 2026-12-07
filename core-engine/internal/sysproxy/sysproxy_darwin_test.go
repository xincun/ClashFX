//go:build darwin

package sysproxy

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestDarwinBackendWithFakeNetworksetup(t *testing.T) {
	cmdDir := t.TempDir()
	logFile := filepath.Join(cmdDir, "calls.log")
	stateFile := filepath.Join(cmdDir, "state.env")

	routeScript := `#!/bin/sh
echo "   route to: default"
echo "    gateway: 192.168.2.1"
echo "  interface: en0"
`
	if err := os.WriteFile(filepath.Join(cmdDir, "route"), []byte(routeScript), 0755); err != nil {
		t.Fatal(err)
	}

	nsScript := fmt.Sprintf(`#!/bin/sh
printf '%%s\n' "$*" >> %q
cmd="$1"
svc="$2"
case "$cmd" in
  -listnetworkserviceorder)
    cat <<'EOF'
An asterisk (*) denotes that a network service is disabled.
(1) AX88179A
(Hardware Port: AX88179A, Device: en7)

(*) Disabled USB
(Hardware Port: Disabled USB, Device: en8)

(2) Thunderbolt Bridge
(Hardware Port: Thunderbolt Bridge, Device: bridge0)

(3) Wi-Fi
(Hardware Port: Wi-Fi, Device: en0)
EOF
    ;;
  -getwebproxy|-getsecurewebproxy|-getsocksfirewallproxy)
    if [ -f %q ]; then
      . %q
      echo "Enabled: $ENABLED"
      echo "Server: $HOST"
      echo "Port: $PORT"
    else
      echo "Enabled: No"
      echo "Server: "
      echo "Port: 0"
    fi
    ;;
  -getproxybypassdomains)
    if [ -f %q.bypass ]; then
      cat %q.bypass
    else
      echo "There aren't any bypass domains set on $svc."
    fi
    ;;
  -getautoproxyurl)
    echo "URL: (null)"
    echo "Enabled: No"
    ;;
  -setwebproxy)
    printf 'ENABLED=Yes\nHOST=%%s\nPORT=%%s\n' "$3" "$4" > %q
    ;;
  -setwebproxystate)
    if [ "$3" = "off" ]; then
      printf 'ENABLED=No\nHOST=\nPORT=0\n' > %q
    fi
    ;;
  -setproxybypassdomains)
    shift 2
    : > %q.bypass
    for d in "$@"; do
      if [ "$d" = "Empty" ]; then
        rm -f %q.bypass
        break
      fi
      printf '%%s\n' "$d" >> %q.bypass
    done
    ;;
esac
`, logFile, stateFile, stateFile, stateFile, stateFile, stateFile, stateFile, stateFile, stateFile, stateFile)
	if err := os.WriteFile(filepath.Join(cmdDir, "networksetup"), []byte(nsScript), 0755); err != nil {
		t.Fatal(err)
	}

	t.Setenv("CLASHFX_DISABLE_OS_SYSPROXY", "")
	t.Setenv("CLASHFX_DARWIN_CMD_DIR", cmdDir)
	backend := NewOSBackend()
	if _, isMem := backend.(*memoryBackend); isMem {
		t.Fatal("expected *darwinBackend when CLASHFX_DARWIN_CMD_DIR is set")
	}

	mgr := NewManager(t.TempDir(), backend)
	if err := mgr.Apply(7890, "127.0.0.1,192.168.0.0/16"); err != nil {
		t.Fatalf("Apply failed: %v", err)
	}
	st, err := backend.ReadState()
	if err != nil {
		t.Fatal(err)
	}
	if st.ProxyEnable != 1 || st.ProxyServer != "127.0.0.1:7890" || !strings.Contains(st.ProxyOverride, "192.168.0.0/16") {
		t.Fatalf("unexpected Darwin ReadState after Apply: %+v", st)
	}

	callsBytes, err := os.ReadFile(logFile)
	if err != nil {
		t.Fatal(err)
	}
	calls := string(callsBytes)
	if strings.Contains(calls, "Disabled USB") || strings.Contains(calls, "Thunderbolt Bridge") {
		t.Fatalf("disabled or bridge service should not be mutated:\n%s", calls)
	}
	if !strings.Contains(calls, "-setwebproxy Wi-Fi 127.0.0.1 7890") || !strings.Contains(calls, "-setsocksfirewallproxystate Wi-Fi on") {
		t.Fatalf("expected web+socks proxy configured on Wi-Fi:\n%s", calls)
	}

	if err := mgr.Restore(); err != nil {
		t.Fatalf("Restore failed: %v", err)
	}
	restored, err := backend.ReadState()
	if err != nil {
		t.Fatal(err)
	}
	if restored.ProxyEnable != 0 {
		t.Fatalf("expected ProxyEnable=0 after Restore, got %+v", restored)
	}
}

func TestDarwinLegacyTunDNSCleanup(t *testing.T) {
	cmdDir := t.TempDir()
	logFile := filepath.Join(cmdDir, "dns-calls.log")

	nsScript := fmt.Sprintf(`#!/bin/sh
printf '%%s\n' "$*" >> %q
cmd="$1"
svc="$2"
case "$cmd" in
  -listallnetworkservices)
    cat <<'EOF'
An asterisk (*) denotes that a network service is disabled.
AX88179A
Wi-Fi
EOF
    ;;
  -getdnsservers)
    if [ "$svc" = "AX88179A" ]; then
      echo "198.18.0.2"
    else
      echo "There aren't any DNS Servers set on $svc."
    fi
    ;;
esac
`, logFile)
	if err := os.WriteFile(filepath.Join(cmdDir, "networksetup"), []byte(nsScript), 0755); err != nil {
		t.Fatal(err)
	}
	for _, tool := range []string{"dscacheutil", "killall"} {
		script := fmt.Sprintf("#!/bin/sh\nprintf '%s %%s\\n' \"$*\" >> %q\n", tool, logFile)
		if err := os.WriteFile(filepath.Join(cmdDir, tool), []byte(script), 0755); err != nil {
			t.Fatal(err)
		}
	}

	// 1. Plist-based discovery (catches HiddenConfiguration services and preserves secondary custom DNS).
	plistPath := filepath.Join(t.TempDir(), "preferences.plist")
	plistJSON := `{
  "NetworkServices": {
    "SVC-WIFI": {
      "UserDefinedName": "Wi-Fi",
      "DNS": {"ServerAddresses": ["198.18.0.2"]}
    },
    "SVC-HIDDEN-EN5": {
      "UserDefinedName": "Ethernet Adapter (en5)",
      "Interface": {"HiddenConfiguration": true},
      "DNS": {"ServerAddresses": ["198.18.0.2", "8.8.8.8"]}
    },
    "SVC-CLEAN": {
      "UserDefinedName": "Thunderbolt Bridge",
      "DNS": {"ServerAddresses": ["1.1.1.1"]}
    }
  }
}`
	if err := os.WriteFile(plistPath, []byte(plistJSON), 0600); err != nil {
		t.Fatal(err)
	}

	cleaned, err := cleanLegacyTunDNS(plistPath, cmdDir)
	if err != nil {
		t.Fatalf("cleanLegacyTunDNS(plist) failed: %v", err)
	}
	if len(cleaned) != 2 || cleaned[0] != "Ethernet Adapter (en5)" || cleaned[1] != "Wi-Fi" {
		t.Fatalf("cleaned = %v, want [Ethernet Adapter (en5) Wi-Fi]", cleaned)
	}
	rawCalls, err := os.ReadFile(logFile)
	if err != nil {
		t.Fatal(err)
	}
	calls := string(rawCalls)
	if !strings.Contains(calls, "-setdnsservers Wi-Fi Empty") {
		t.Fatalf("expected Wi-Fi reset to Empty, got:\n%s", calls)
	}
	if !strings.Contains(calls, "-setdnsservers Ethernet Adapter (en5) 8.8.8.8") {
		t.Fatalf("expected hidden Ethernet Adapter (en5) to keep 8.8.8.8, got:\n%s", calls)
	}
	if strings.Contains(calls, "Thunderbolt Bridge") {
		t.Fatalf("clean service Thunderbolt Bridge should not be modified:\n%s", calls)
	}
	if !strings.Contains(calls, "dscacheutil -flushcache") || !strings.Contains(calls, "killall -HUP mDNSResponder") {
		t.Fatalf("expected DNS cache flush commands, got:\n%s", calls)
	}

	// 2. Fallback discovery via networksetup when preferences.plist is unavailable.
	_ = os.Remove(logFile)
	fbCleaned, err := cleanLegacyTunDNS("", cmdDir)
	if err != nil {
		t.Fatalf("cleanLegacyTunDNS(fallback) failed: %v", err)
	}
	if len(fbCleaned) != 1 || fbCleaned[0] != "AX88179A" {
		t.Fatalf("fallback cleaned = %v, want [AX88179A]", fbCleaned)
	}
}

func TestDarwinCaptivePortalFastSuspendAndMultiServiceResume(t *testing.T) {
	cmdDir := t.TempDir()
	logFile := filepath.Join(cmdDir, "calls.log")
	stateDir := filepath.Join(cmdDir, "svc-state")
	if err := os.MkdirAll(stateDir, 0755); err != nil {
		t.Fatal(err)
	}

	routeScript := `#!/bin/sh
echo "   route to: default"
echo "    gateway: 30.45.240.1"
echo "  interface: en0"
`
	if err := os.WriteFile(filepath.Join(cmdDir, "route"), []byte(routeScript), 0755); err != nil {
		t.Fatal(err)
	}

	nsScript := fmt.Sprintf(`#!/bin/sh
printf '%%s\n' "$*" >> %q
cmd="$1"
svc="$2"
safe=$(printf '%%s' "$svc" | tr ' /' '__')
f=%q/"$safe"
case "$cmd" in
  -listnetworkserviceorder)
    cat <<'EOF'
(1) AX88179A
(Hardware Port: AX88179A, Device: en7)

(2) Wi-Fi
(Hardware Port: Wi-Fi, Device: en0)
EOF
    ;;
  -getwebproxy|-getsecurewebproxy|-getsocksfirewallproxy)
    if [ -f "$f.env" ]; then
      . "$f.env"
      echo "Enabled: $ENABLED"
      echo "Server: $HOST"
      echo "Port: $PORT"
    else
      echo "Enabled: No"
      echo "Server: "
      echo "Port: 0"
    fi
    ;;
  -getproxybypassdomains)
    if [ -f "$f.bypass" ]; then
      cat "$f.bypass"
    else
      echo "There aren't any bypass domains set on $svc."
    fi
    ;;
  -getautoproxyurl)
    echo "URL: (null)"
    echo "Enabled: No"
    ;;
  -setwebproxy)
    printf 'ENABLED=Yes\nHOST=%%s\nPORT=%%s\n' "$3" "$4" > "$f.env"
    ;;
  -setwebproxystate)
    if [ "$3" = "off" ]; then
      printf 'ENABLED=No\nHOST=\nPORT=0\n' > "$f.env"
    fi
    ;;
  -setproxybypassdomains)
    shift 2
    : > "$f.bypass"
    for d in "$@"; do
      if [ "$d" = "Empty" ]; then
        rm -f "$f.bypass"
        break
      fi
      printf '%%s\n' "$d" >> "$f.bypass"
    done
    ;;
esac
`, logFile, stateDir)
	if err := os.WriteFile(filepath.Join(cmdDir, "networksetup"), []byte(nsScript), 0755); err != nil {
		t.Fatal(err)
	}

	t.Setenv("CLASHFX_DISABLE_OS_SYSPROXY", "")
	t.Setenv("CLASHFX_DARWIN_CMD_DIR", cmdDir)

	backend := NewOSBackend()
	mgr := NewManager(t.TempDir(), backend)

	// 1. Apply configures both Wi-Fi (en0) and AX88179A (en7) and caches device->service mapping.
	if err := mgr.Apply(7890, "127.0.0.1,captive.apple.com"); err != nil {
		t.Fatalf("Apply failed: %v", err)
	}
	if err := os.WriteFile(logFile, nil, 0644); err != nil {
		t.Fatal(err)
	}

	// 2. SuspendForCaptivePortal("en0") must use cached service name (no -listnetworkserviceorder)
	// and only turn off web/secureweb/socks on Wi-Fi without touching AX88179A or bypass domains.
	if err := mgr.SuspendForCaptivePortal("en0"); err != nil {
		t.Fatalf("SuspendForCaptivePortal(en0) failed: %v", err)
	}
	if !mgr.IsCaptiveSuspended() {
		t.Fatal("expected IsCaptiveSuspended() == true")
	}
	callsBytes, err := os.ReadFile(logFile)
	if err != nil {
		t.Fatal(err)
	}
	calls := string(callsBytes)
	if strings.Contains(calls, "-listnetworkserviceorder") {
		t.Fatalf("expected cached en0->Wi-Fi lookup without -listnetworkserviceorder, got:\n%s", calls)
	}
	if strings.Contains(calls, "AX88179A") || strings.Contains(calls, "-setproxybypassdomains") {
		t.Fatalf("captive fast-suspend must not touch unrelated services or bypass list:\n%s", calls)
	}
	for _, want := range []string{
		"-setwebproxystate Wi-Fi off",
		"-setsecurewebproxystate Wi-Fi off",
		"-setsocksfirewallproxystate Wi-Fi off",
	} {
		if !strings.Contains(calls, want) {
			t.Fatalf("expected %q in calls:\n%s", want, calls)
		}
	}

	// 3. Idempotent repeat call on same captive interface emits zero additional commands.
	if err := os.WriteFile(logFile, nil, 0644); err != nil {
		t.Fatal(err)
	}
	if err := mgr.SuspendForCaptivePortal("en0"); err != nil {
		t.Fatalf("repeat SuspendForCaptivePortal(en0) failed: %v", err)
	}
	if repeatCalls, _ := os.ReadFile(logFile); len(strings.TrimSpace(string(repeatCalls))) != 0 {
		t.Fatalf("expected zero calls on idempotent captive suspend, got:\n%s", string(repeatCalls))
	}

	// 4. Even though AX88179A still has ProxyEnable=1 (so ReadState falls through to AX88179A),
	// ReconcileIfExpected MUST recognize captiveSuspended=true and re-enable Wi-Fi proxy!
	repaired, err := mgr.ReconcileIfExpected(true, 7890, "127.0.0.1,captive.apple.com")
	if err != nil {
		t.Fatalf("ReconcileIfExpected failed: %v", err)
	}
	if !repaired {
		t.Fatal("expected ReconcileIfExpected to repair Wi-Fi proxy after captive suspension even when secondary service stayed enabled")
	}
	if mgr.IsCaptiveSuspended() {
		t.Fatal("expected IsCaptiveSuspended() == false after ReconcileIfExpected")
	}
	wifiEnv, _ := os.ReadFile(filepath.Join(stateDir, "Wi-Fi.env"))
	if !strings.Contains(string(wifiEnv), "ENABLED=Yes") {
		t.Fatalf("expected Wi-Fi proxy restored to Enabled=Yes, got:\n%s", string(wifiEnv))
	}
}
