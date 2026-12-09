package xorg

import (
	"bufio"
	"bytes"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/m1k1o/neko/server/pkg/types"
)

// Run on a disposable display: xvfb-run -a env NEKO_TEST_X11=1 go test ./pkg/xorg
func openKeyboard(t *testing.T) {
	t.Helper()
	if os.Getenv("NEKO_TEST_X11") != "1" {
		t.Skip("needs a disposable X display")
	}
	if DisplayOpen(os.Getenv("DISPLAY")) {
		t.Fatal("open X display")
	}
}

func keymap(t *testing.T) []byte {
	t.Helper()
	out, err := exec.Command("xmodmap", "-pke").Output()
	if err != nil {
		t.Fatal(err)
	}
	return out
}

func keyboardProbe(t *testing.T) string {
	t.Helper()
	path := filepath.Join(t.TempDir(), "keyboard")
	if out, err := exec.Command("cc", "testdata/keyboard.c", "scratch.c", "-lX11", "-lXtst", "-o", path).CombinedOutput(); err != nil {
		t.Fatalf("build keyboard probe: %v: %s", err, out)
	}
	return path
}

func TestScratchDeliveryRechecksFocusAndMapping(t *testing.T) {
	openKeyboard(t)
	t.Cleanup(DisplayClose)
	if out, err := exec.Command(keyboardProbe(t), "delivery-race").CombinedOutput(); err != nil {
		t.Fatalf("scratch delivery race: %v: %s", err, out)
	}
}

func TestScratchPreservesCaseWithCapsLock(t *testing.T) {
	openKeyboard(t)
	t.Cleanup(DisplayClose)
	cmd := exec.Command(keyboardProbe(t), "capslock-case")
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		cmd.Process.Kill()
		cmd.Wait()
	})
	reader := bufio.NewReader(stdout)
	if line, _ := reader.ReadString('\n'); line != "ready\n" {
		t.Fatalf("capslock receiver did not take focus: %q", line)
	}
	SetKeyboardModifier(KbdModCapsLock, true)
	t.Cleanup(func() { SetKeyboardModifier(KbdModCapsLock, false) })

	// A GTK client such as Chromium upper-cases a scratch key that arrives
	// with the lock set, so a lowercase letter has to arrive without it. Keys
	// the lock cannot change keep it.
	for _, key := range []struct {
		sym   uint32
		lower bool
	}{
		{'a', true},        // not in the layout while the lock is on
		{0x00e9, true},     // é
		{0x0100044f, true}, // я
		{0x00e9, true},     // a cached slot
		{'A', false},       // a layout key
		{0x00c9, false},    // É
		{0x0100ac00, false},
	} {
		tap(t, key.sym)
		line, err := reader.ReadString('\n')
		if err != nil {
			t.Fatalf("read key %#x: %v", key.sym, err)
		}
		var state uint32
		var got uint32
		if _, err := fmt.Sscanf(line, "%x %x", &state, &got); err != nil {
			t.Fatalf("parse receiver output %q: %v", line, err)
		}
		if locked := state&uint32(KbdModCapsLock) != 0; locked == key.lower {
			t.Fatalf("key %#x arrived with CapsLock state %v", key.sym, locked)
		}
		if got != key.sym {
			t.Fatalf("CapsLock altered key: got %#x, want %#x", got, key.sym)
		}
		if GetKeyboardModifiers()&KbdModCapsLock == 0 {
			t.Fatalf("key %#x left CapsLock off", key.sym)
		}
	}
}

// Chromium answers pings, so its keys take the path that waits for the client
// before recycling a slot and after remapping it.
func TestScratchRecyclingThroughPingingClient(t *testing.T) {
	openKeyboard(t)
	t.Cleanup(DisplayClose)
	// A stall shorter than the ping timeout delays keys without losing any.
	cmd := exec.Command(keyboardProbe(t), "pong", "700")
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		cmd.Process.Kill()
		cmd.Wait()
	})
	reader := bufio.NewReader(stdout)
	if line, _ := reader.ReadString('\n'); line != "ready\n" {
		t.Fatalf("receiver did not take focus: %q", line)
	}
	lines := make(chan string, 1024)
	go func() {
		defer close(lines)
		for {
			line, err := reader.ReadString('\n')
			if err != nil {
				return
			}
			lines <- line
		}
	}()

	// Several times the pool of distinct symbols. In between, layout keys and
	// earlier symbols, some still mapped and some since recycled.
	const first = 0x0100ac00
	var want []uint32
	for i := uint32(0); i < 60; i++ {
		for _, sym := range []uint32{first + i, 'a', first + i/3} {
			tap(t, sym)
			want = append(want, sym)
		}
	}
	for i, sym := range want {
		select {
		case line := <-lines:
			var state, got uint32
			if _, err := fmt.Sscanf(line, "%x %x", &state, &got); err != nil {
				t.Fatalf("parse receiver output %q: %v", line, err)
			}
			if got != sym {
				t.Fatalf("key %d: client read %#x, want %#x", i, got, sym)
			}
		case <-time.After(5 * time.Second):
			t.Fatalf("client did not receive key %d of %d", i, len(want))
		}
	}
}

func TestUnresponsiveKeyboardTarget(t *testing.T) {
	openKeyboard(t)
	t.Cleanup(DisplayClose)
	probe := keyboardProbe(t)
	cmd := exec.Command(probe, "no-pong")
	stdin, err := cmd.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		stdin.Close()
		cmd.Process.Kill()
		cmd.Wait()
	})
	if line, _ := bufio.NewReader(stdout).ReadString('\n'); line != "ready\n" {
		t.Fatal("ping target did not take focus")
	}
	const sym = 0x0100ac00
	if err := KeyDown(sym); !errors.Is(err, types.ErrKeyNotSent) || !strings.HasSuffix(err.Error(), ": focused client did not answer ping") {
		t.Fatalf("unacknowledged key: got %v, want ErrKeyNotSent for the ping", err)
	}
	out, err := exec.Command(probe, "root-substructure").CombinedOutput()
	if err != nil {
		t.Fatalf("root-substructure probe: %v: %s", err, out)
	}
	if got := strings.TrimSpace(string(out)); got != "clear" {
		t.Fatalf("root SubstructureNotifyMask after ping timeout = %q, want clear", got)
	}
	if err := KeyUp(sym); err == nil || err.Error() != "key was not down" {
		t.Fatalf("expected an unmatched release without the keysym, got %v", err)
	}
	// A burst queued behind the timeout must not wait out another timeout per key.
	start := time.Now()
	for i := uint32(1); i <= 4; i++ {
		if err := KeyDown(sym + i); !errors.Is(err, types.ErrKeyNotSent) || !strings.HasSuffix(err.Error(), ": focused client timed out on an earlier key") {
			t.Fatalf("unresponsive target accepted a queued key: %v", err)
		}
	}
	if elapsed := time.Since(start); elapsed >= time.Second {
		t.Fatalf("queued keys waited %v after the first timeout", elapsed)
	}
	tap(t, 'a') // normal layout keys still work
	if _, err := stdin.Write([]byte("r")); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(4 * time.Second)
	for {
		if err := KeyDown(sym); err == nil {
			break
		} else if !errors.Is(err, types.ErrKeyNotSent) || time.Now().After(deadline) {
			t.Fatalf("target did not recover: %v", err)
		}
		time.Sleep(20 * time.Millisecond)
	}
	if err := KeyUp(sym); err != nil {
		t.Fatal(err)
	}
}

func TestLayoutTakeoverOfLeasedScratchKey(t *testing.T) {
	openKeyboard(t)
	t.Cleanup(DisplayClose)
	const sym = 0x00ab // guillemotleft: absent from default US layout
	tap(t, sym)
	var code int
	for _, line := range strings.Split(string(keymap(t)), "\n") {
		var c int
		var name string
		if _, err := fmt.Sscanf(line, "keycode %d = %s", &c, &name); err == nil && name == "guillemotleft" {
			code = c
			break
		}
	}
	if code == 0 {
		t.Fatal("missing scratch mapping for guillemotleft")
	}
	remap := func(expr string) {
		t.Helper()
		if out, err := exec.Command("xmodmap", "-e", fmt.Sprintf("keycode %d = %s", code, expr)).CombinedOutput(); err != nil {
			t.Fatalf("xmodmap: %v: %s", err, out)
		}
	}
	// A layout change reassigns the previously leased keycode to a multi-level
	// layout key whose level-0 keysym still matches the stale lease.
	remap("guillemotleft guillemotright")
	t.Cleanup(func() { remap("") })
	tap(t, sym)
}

func tap(t *testing.T, key uint32) {
	t.Helper()
	if err := KeyDown(key); err != nil {
		t.Fatal(err)
	}
	if err := KeyUp(key); err != nil {
		t.Fatal(err)
	}
}

// Keep the parent connected so closing the last client cannot reset Xvfb
// and make a broken cleanup look successful. The child has its own leases.
func keyboardChild(t *testing.T, mode string) {
	t.Helper()
	cmd := exec.Command(os.Args[0], "-test.run=^TestScratchKeycodes$")
	cmd.Env = append(os.Environ(), "NEKO_KEYBOARD_CHILD="+mode)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("%s: %v\n%s", mode, err, out)
	}
}

func TestScratchKeycodes(t *testing.T) {
	openKeyboard(t)
	const first = 0x0100ac00
	const held, replaced, live = first + 1000, first + 1001, first + 1002
	switch os.Getenv("NEKO_KEYBOARD_CHILD") {
	case "clean":
		DisplayClose()
		return
	case "orphan":
		// Fill the pool, then exit without running neko's display cleanup.
		for i := uint32(0); i < 32; i++ {
			tap(t, first+i)
		}
		for _, sym := range []uint32{held, replaced} {
			if err := KeyDown(sym); err != nil {
				t.Fatal(err)
			}
		}
		return
	case "recycle":
		if err := KeyDown(first + 31); !errors.Is(err, types.ErrKeyNotSent) {
			t.Fatalf("already held scratch key: got %v, want ErrKeyNotSent", err)
		}
		// The first unused keysym has to recycle a slot owned by the old
		// process. Hold every slot, then verify the next press is rejected.
		var n uint32
		for ; n < 256; n++ {
			if KeyDown(first+32+n) != nil {
				break
			}
		}
		if n == 0 || n == 256 {
			t.Fatalf("unexpected capacity %d", n)
		}
		if KeyUp(first+32+n) == nil {
			t.Fatal("released a key that failed to press")
		}
		for i := uint32(0); i < n; i++ {
			if err := KeyUp(first + 32 + i); err != nil {
				t.Fatal(err)
			}
		}
		// Cycle through uncased AND cased symbols, exercising the slot
		// transition the Hangul-only stream didn't cover. Test ordinary keys too.
		for i := uint32(0); i < 300; i++ {
			tap(t, first+300+i)
			tap(t, 0x01000531+i%38) // uppercase Armenian
		}
		tap(t, 'a')
		if err := KeyDown(0xffe1); err != nil {
			t.Fatal(err)
		}
		tap(t, 'A')
		DisplayClose() // releases the held Shift as well
		return
	}
	t.Cleanup(DisplayClose)
	before := keymap(t)
	// A second live connection must never be mistaken for a crashed injector.
	if err := KeyDown(live); err != nil {
		t.Fatal(err)
	}
	keyboardChild(t, "orphan")
	codes := map[uint32]int{}
	for _, line := range strings.Split(string(keymap(t)), "\n") {
		var code int
		var sym uint32
		if _, err := fmt.Sscanf(line, "keycode %d = U%x", &code, &sym); err == nil {
			codes[0x01000000|sym] = code
		}
	}
	heldCode, foreignCode, liveCode, releasedCode := codes[held], codes[replaced], codes[live], codes[first+31]
	if heldCode == 0 || foreignCode == 0 || liveCode == 0 || releasedCode == 0 {
		t.Fatal("missing scratch mappings")
	}
	probe := keyboardProbe(t)
	key := func(action string, code int) string {
		t.Helper()
		out, err := exec.Command(probe, action, fmt.Sprint(code)).CombinedOutput()
		if err != nil {
			t.Fatalf("keyboard probe: %v: %s", err, out)
		}
		return strings.TrimSpace(string(out))
	}
	if key("state", heldCode) != "down" {
		t.Fatal("the orphaned press did not survive client exit")
	}
	// A different X client holds a previously released scratch key and also
	// remaps one of the orphaned presses. Neither is ours to release.
	remap := func(expr string) {
		t.Helper()
		if out, err := exec.Command("xmodmap", "-e", fmt.Sprintf("keycode %d = %s", foreignCode, expr)).CombinedOutput(); err != nil {
			t.Fatalf("xmodmap: %v: %s", err, out)
		}
	}
	remap("F13")
	t.Cleanup(func() { remap("") })
	key("down", releasedCode)
	keyboardChild(t, "recycle")
	for code, want := range map[int]string{heldCode: "up", foreignCode: "down", releasedCode: "down", liveCode: "down"} {
		if got := key("state", code); got != want {
			t.Errorf("keycode %d after restart: %s, want %s", code, got, want)
		}
	}
	if !bytes.Contains(keymap(t), []byte(fmt.Sprintf("keycode %3d = F13", foreignCode))) {
		t.Fatal("overwrote a foreign mapping")
	}
	key("up", releasedCode)
	key("up", foreignCode)
	if err := KeyUp(live); err != nil {
		t.Fatal(err)
	}
	remap("")
	// The parent keeps Xvfb alive; another graceful exit cleans the now-free slot.
	keyboardChild(t, "clean")
	if !bytes.Equal(before, keymap(t)) {
		t.Error("layout was not restored")
	}
}
