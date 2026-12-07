//go:build windows

package ailock

import (
	"path/filepath"
	"strings"
	"sync"
	"time"
	"unsafe"

	"golang.org/x/sys/windows"
)

var enableDebugPrivOnce sync.Once

// enableDebugPrivilegeWindows best-effort enables SeDebugPrivilege on the current
// process token so elevated installers (Administrator/SYSTEM) can query image paths
// and terminate protected AI apps running in other user sessions or WindowsApps containers.
func enableDebugPrivilegeWindows() {
	enableDebugPrivOnce.Do(func() {
		var tok windows.Token
		if err := windows.OpenProcessToken(
			windows.CurrentProcess(),
			windows.TOKEN_ADJUST_PRIVILEGES|windows.TOKEN_QUERY,
			&tok,
		); err != nil {
			return
		}
		defer tok.Close()

		privName, err := windows.UTF16PtrFromString("SeDebugPrivilege")
		if err != nil {
			return
		}
		var luid windows.LUID
		if err := windows.LookupPrivilegeValue(nil, privName, &luid); err != nil {
			return
		}
		tp := windows.Tokenprivileges{
			PrivilegeCount: 1,
			Privileges: [1]windows.LUIDAndAttributes{{
				Luid:       luid,
				Attributes: windows.SE_PRIVILEGE_ENABLED,
			}},
		}
		_ = windows.AdjustTokenPrivileges(tok, false, &tp, 0, nil, nil)
	})
}

func queryProcessImagePathWindows(pid uint32) string {
	h, err := windows.OpenProcess(windows.PROCESS_QUERY_LIMITED_INFORMATION, false, pid)
	if err != nil {
		return ""
	}
	defer windows.CloseHandle(h)

	buf := make([]uint16, 1024)
	size := uint32(len(buf))
	if err := windows.QueryFullProcessImageName(h, 0, &buf[0], &size); err != nil || size == 0 {
		return ""
	}
	return windows.UTF16ToString(buf[:size])
}

func listOSProcesses() ([]ProcessEntry, error) {
	enableDebugPrivilegeWindows()

	snap, err := windows.CreateToolhelp32Snapshot(windows.TH32CS_SNAPPROCESS, 0)
	if err != nil {
		return nil, err
	}
	defer windows.CloseHandle(snap)

	var pe windows.ProcessEntry32
	pe.Size = uint32(unsafe.Sizeof(pe))
	if err := windows.Process32First(snap, &pe); err != nil {
		return nil, err
	}

	var out []ProcessEntry
	for {
		pid := int(pe.ProcessID)
		if pid > 0 {
			name := strings.TrimSpace(windows.UTF16ToString(pe.ExeFile[:]))
			exePath := queryProcessImagePathWindows(pe.ProcessID)
			if name == "" && exePath != "" {
				name = filepath.Base(strings.ReplaceAll(exePath, `\`, "/"))
			}
			out = append(out, ProcessEntry{
				PID:     pid,
				Name:    name,
				ExePath: exePath,
			})
		}
		if err := windows.Process32Next(snap, &pe); err != nil {
			break
		}
	}
	return out, nil
}

func terminatePIDs(pids []int) int {
	enableDebugPrivilegeWindows()

	// Issue TerminateProcess to all matched PIDs first so parent processes cannot
	// respawn helper children while we wait on earlier handles to finish exiting.
	handles := make([]windows.Handle, 0, len(pids))
	seen := make(map[int]bool, len(pids))
	terminated := 0
	for _, pid := range pids {
		if pid <= 0 || seen[pid] {
			continue
		}
		seen[pid] = true
		h, err := windows.OpenProcess(windows.PROCESS_TERMINATE|windows.SYNCHRONIZE, false, uint32(pid))
		if err != nil {
			continue
		}
		if tErr := windows.TerminateProcess(h, 1); tErr == nil {
			terminated++
			handles = append(handles, h)
		} else {
			_ = windows.CloseHandle(h)
		}
	}

	deadline := time.Now().Add(1500 * time.Millisecond)
	for _, h := range handles {
		if remaining := time.Until(deadline); remaining > 0 {
			waitMs := uint32(remaining.Milliseconds())
			if waitMs == 0 {
				waitMs = 1
			}
			_, _ = windows.WaitForSingleObject(h, waitMs)
		}
		_ = windows.CloseHandle(h)
	}
	return terminated
}
