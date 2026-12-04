package xorg

import (
	"bytes"
	"fmt"
	"os"
	"os/exec"
	"strings"
	"testing"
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
	switch os.Getenv("NEKO_KEYBOARD_CHILD") {
	case "orphan":
		// Fill the pool, then exit without running neko's display cleanup.
		for i := uint32(0); i < 32; i++ {
			tap(t, first+i)
		}
		return
	case "recycle":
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
	keyboardChild(t, "orphan")
	after := keymap(t)
	var code int
	for _, line := range strings.Split(string(after), "\n") {
		if strings.Contains(line, "UAC") {
			if _, err := fmt.Sscanf(line, "keycode %d =", &code); err != nil {
				t.Fatal(err)
			}
			break
		}
	}
	if code == 0 {
		t.Fatal("missing orphaned mapping")
	}
	// Another application claimed a slot before the restart. It is not ours
	// to overwrite or clear, even though it is still listed in the journal.
	remap := func(expr string) {
		t.Helper()
		if out, err := exec.Command("xmodmap", "-e", fmt.Sprintf("keycode %d = %s", code, expr)).CombinedOutput(); err != nil {
			t.Fatalf("xmodmap: %v: %s", err, out)
		}
	}
	remap("F13")
	t.Cleanup(func() { remap("") })
	keyboardChild(t, "recycle")
	if !bytes.Contains(keymap(t), []byte(fmt.Sprintf("keycode %3d = F13", code))) {
		t.Fatal("overwrote a foreign mapping")
	}
	remap("")
	if !bytes.Equal(before, keymap(t)) {
		t.Error("layout was not restored")
	}
}
