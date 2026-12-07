//go:build darwin

package features

import (
	"path/filepath"
	"testing"
)

func TestParseDarwinCaptiveKeysAndDict(t *testing.T) {
	listOut := `
  subKey [0] = State:/Network/Interface/en0/CaptiveNetwork
  subKey [1] = State:/Network/Interface/utun8/CaptiveNetwork
  subKey [2] = State:/Network/Interface/bridge100/CaptiveNetwork
  subKey [3] = State:/Network/Interface/en7/CaptiveNetwork
  subKey [4] = State:/Network/Interface/en0/CaptiveNetwork
`
	ifaces := ParseDarwinCaptiveKeys(listOut)
	if len(ifaces) != 2 || ifaces[0] != "en0" || ifaces[1] != "en7" {
		t.Fatalf("ParseDarwinCaptiveKeys = %v, want [en0 en7]", ifaces)
	}

	online := ParseDarwinCaptiveNetworkDict("en0", `<dictionary> {
  Stage : Online
  WaitingOnUI : FALSE
}`)
	if online.Active || online.WaitingOnUI || online.Stage != "Online" {
		t.Fatalf("expected Online to be inactive, got %+v", online)
	}

	offline := ParseDarwinCaptiveNetworkDict("en0", `<dictionary> {
  Stage : Offline
  WaitingOnUI : FALSE
}`)
	if offline.Active {
		t.Fatalf("expected Offline to be inactive, got %+v", offline)
	}

	for _, stage := range []string{"Maintain", "Detecting", "Redirect", "Authenticating", "UIRequired", "Websheet"} {
		st := ParseDarwinCaptiveNetworkDict("en0", "<dictionary> {\n  Stage : "+stage+"\n  WaitingOnUI : FALSE\n}")
		if !st.Active || st.Interface != "en0" || st.Stage != stage {
			t.Fatalf("expected stage %q to be active, got %+v", stage, st)
		}
	}

	waiting := ParseDarwinCaptiveNetworkDict("en0", `<dictionary> {
  Stage : CustomStage
  WaitingOnUI : TRUE
}`)
	if !waiting.Active || !waiting.WaitingOnUI {
		t.Fatalf("expected WaitingOnUI=TRUE to be active, got %+v", waiting)
	}
}

func TestDetectCaptivePortalWithStubbedScutil(t *testing.T) {
	orig := runDarwinScutilFn
	t.Cleanup(func() { runDarwinScutilFn = orig })

	runDarwinScutilFn = func(stdin string) string {
		switch {
		case stdin == "list State:/Network/Interface/[^/]+/CaptiveNetwork\n":
			return "  subKey [0] = State:/Network/Interface/utun8/CaptiveNetwork\n  subKey [1] = State:/Network/Interface/en0/CaptiveNetwork\n"
		case stdin == "show State:/Network/Interface/en0/CaptiveNetwork\n":
			return "<dictionary> {\n  Stage : UIRequired\n  WaitingOnUI : TRUE\n}\n"
		default:
			return ""
		}
	}

	t.Setenv("CLASHFX_DISABLE_OS_SYSPROXY", "")
	t.Setenv("CLASHFX_DARWIN_CMD_DIR", t.TempDir())

	st := DetectCaptivePortal()
	if !st.Active || st.Interface != "en0" || st.Stage != "UIRequired" || !st.WaitingOnUI {
		t.Fatalf("DetectCaptivePortal() = %+v, want active en0 UIRequired WaitingOnUI=true", st)
	}

	// Verify resolveDarwinCaptiveCmd honors CLASHFX_DARWIN_CMD_DIR.
	if got := resolveDarwinCaptiveCmd("scutil", "/usr/sbin/scutil"); filepath.Base(got) != "scutil" || got == "/usr/sbin/scutil" {
		t.Fatalf("unexpected resolveDarwinCaptiveCmd result: %q", got)
	}

	// When CLASHFX_DISABLE_OS_SYSPROXY=1 is set, DetectCaptivePortal must short-circuit to inactive.
	t.Setenv("CLASHFX_DISABLE_OS_SYSPROXY", "1")
	if disabled := DetectCaptivePortal(); disabled.Active {
		t.Fatalf("expected inactive when CLASHFX_DISABLE_OS_SYSPROXY=1, got %+v", disabled)
	}
}
