//go:build windows

package service

import (
	"os/exec"
	"testing"
	"time"
)

//go:noinline
func burnStackAndAttach(depth int, cmd *exec.Cmd) *childGuard {
	var pad [64]byte
	pad[0] = byte(depth)
	if depth > 0 {
		return burnStackAndAttach(depth-1, cmd)
	}
	guard := attachChildGuard(cmd)
	_ = pad[0]
	return guard
}

//go:noinline
func burnStackAndActivePID(depth int, guard *childGuard, cmd *exec.Cmd, exitSig *coreExitSignal) (bool, int) {
	var pad [64]byte
	pad[0] = byte(depth)
	if depth > 0 {
		return burnStackAndActivePID(depth-1, guard, cmd, exitSig)
	}
	running, pid := guard.activePID(cmd, exitSig)
	_ = pad[0]
	return running, pid
}

// TestAttachChildGuardAndActivePIDUnderStackGrowth verifies that goroutine stack growth
// across attachChildGuard / activePID never misreports a live child as dead (which would
// close the KILL_ON_JOB_CLOSE handle and terminate mihomo_core with exit code 0) and never
// leaks a lingering conhost.exe PID after the child exits.
func TestAttachChildGuardAndActivePIDUnderStackGrowth(t *testing.T) {
	cmd := exec.Command("cmd.exe", "/c", "ping -n 30 127.0.0.1 >nul")
	configureChildProcess(cmd)
	if err := cmd.Start(); err != nil {
		t.Fatalf("start helper child: %v", err)
	}
	exitSig := &coreExitSignal{done: make(chan struct{})}
	go func() {
		exitSig.err = cmd.Wait()
		close(exitSig.done)
	}()

	var guard *childGuard
	attachDone := make(chan struct{})
	go func() {
		defer close(attachDone)
		guard = burnStackAndAttach(13, cmd)
	}()
	<-attachDone
	if guard == nil || guard.job == 0 {
		_ = cmd.Process.Kill()
		<-exitSig.done
		t.Fatal("expected Win32 Job Object handle attached to child process under stack growth")
	}
	defer func() {
		guard.closeHandles()
		select {
		case <-exitSig.done:
		case <-time.After(3 * time.Second):
		}
	}()

	wantPID := cmd.Process.Pid
	for depth := 0; depth < 64; depth++ {
		done := make(chan struct{})
		var running bool
		var gotPID int
		go func(d int) {
			defer close(done)
			running, gotPID = burnStackAndActivePID(d, guard, cmd, exitSig)
		}(depth)
		<-done
		if !running || gotPID != wantPID {
			t.Fatalf("depth=%d: expected live child pid=%d, got running=%v pid=%d", depth, wantPID, running, gotPID)
		}
	}

	// Closing the Job Object must kill the child via JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE.
	guard.closeHandles()
	select {
	case <-exitSig.done:
	case <-time.After(3 * time.Second):
		_ = cmd.Process.Kill()
		t.Fatal("expected JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE to terminate child on closeHandles")
	}

	// Once exitSig.done is closed, activePID must immediately report dead (never a lingering conhost PID).
	if running, pid := guard.activePID(cmd, exitSig); running || pid != 0 {
		t.Fatalf("expected activePID=(false, 0) after child exit, got (%v, %d)", running, pid)
	}
}
