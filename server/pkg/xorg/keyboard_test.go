package xorg

import (
	"bytes"
	"os"
	"os/exec"
	"testing"
)

// Run on a disposable display: xvfb-run -a env NEKO_TEST_X11=1 go test ./pkg/xorg
func TestScratchKeycodes(t *testing.T) {
	if os.Getenv("NEKO_TEST_X11") != "1" {
		t.Skip("needs a disposable X display")
	}
	if DisplayOpen(os.Getenv("DISPLAY")) {
		t.Fatal("open X display")
	}
	keymap := func() []byte {
		t.Helper()
		out, err := exec.Command("xmodmap", "-pke").Output()
		if err != nil {
			t.Fatal(err)
		}
		return out
	}
	before := keymap()
	t.Cleanup(func() {
		ResetKeys()
		DisplayClose()
		if !bytes.Equal(before, keymap()) {
			t.Error("layout was not restored")
		}
	})
	const first = 0x0100ac00
	// Hold each spare code. The next press must fail without stealing a held
	// code, sending code zero, or debouncing a key we never pressed.
	var n uint32
	for ; n < 256; n++ {
		if KeyDown(first+n) != nil {
			break
		}
	}
	if n == 0 || n == 256 {
		t.Fatalf("unexpected capacity %d", n)
	}
	if err := KeyUp(first + n); err == nil {
		t.Fatal("released a key that failed to press")
	}
	for i := uint32(0); i < n; i++ {
		if err := KeyUp(first + i); err != nil {
			t.Fatal(err)
		}
	}
	for i := n; i < 300; i++ {
		if err := KeyDown(first + i); err != nil {
			t.Fatalf("character %d: %v", i, err)
		}
		if err := KeyUp(first + i); err != nil {
			t.Fatal(err)
		}
	}
}
