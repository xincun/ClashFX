//go:build !darwin

package features

// DetectCaptivePortal returns inactive on non-darwin platforms where OS captive
// portals do not reject loopback proxies on interface-scoped websheets.
func DetectCaptivePortal() CaptivePortalStatus {
	return CaptivePortalStatus{}
}
