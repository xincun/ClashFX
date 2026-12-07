package features

import "strings"

// CaptivePortalStatus describes whether a physical network interface is
// currently undergoing OS captive portal detection or authentication.
type CaptivePortalStatus struct {
	Active      bool   `json:"active"`
	Interface   string `json:"interface,omitempty"`
	Stage       string `json:"stage,omitempty"`
	WaitingOnUI bool   `json:"waiting_on_ui,omitempty"`
}

// IsActiveCaptiveStage reports whether a macOS CaptiveNetwork Stage/WaitingOnUI
// tuple indicates an active captive portal probe or login websheet.
func IsActiveCaptiveStage(stage string, waitingOnUI bool) bool {
	if waitingOnUI {
		return true
	}
	switch strings.ToLower(strings.TrimSpace(stage)) {
	case "maintain",
		"detecting",
		"probe",
		"redirect",
		"authenticating",
		"captive",
		"uirequired",
		"websheet",
		"presentingui",
		"thirdpartyapp":
		return true
	default:
		return false
	}
}
