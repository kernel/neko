package webrtc

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"slices"
	"strings"
	"testing"

	"github.com/rs/zerolog"

	"github.com/m1k1o/neko/server/internal/config"
	"github.com/m1k1o/neko/server/internal/session"
	"github.com/m1k1o/neko/server/internal/webrtc/payload"
	"github.com/m1k1o/neko/server/pkg/types"
)

type recordingDesktop struct {
	types.DesktopManager
	calls  []string
	keyErr error
}

func (d *recordingDesktop) Move(x, y int) { d.calls = append(d.calls, "Move") }
func (d *recordingDesktop) KeyDown(code uint32) error {
	d.calls = append(d.calls, "KeyDown")
	return d.keyErr
}
func (d *recordingDesktop) KeyUp(code uint32) error {
	d.calls = append(d.calls, "KeyUp")
	return errors.New("no pending key")
}
func (d *recordingDesktop) ButtonDown(code uint32) error {
	d.calls = append(d.calls, "ButtonDown")
	return nil
}

func encodePayload(t *testing.T, order binary.ByteOrder, payload any) []byte {
	t.Helper()
	buffer := &bytes.Buffer{}
	if err := binary.Write(buffer, order, payload); err != nil {
		t.Fatalf("encode payload: %v", err)
	}
	return buffer.Bytes()
}

func TestHandleLegacyInput(t *testing.T) {
	inputs := map[string]any{
		"move":        PayloadMove{PayloadHeader: PayloadHeader{Event: OP_MOVE, Length: 4}, X: 10, Y: 10},
		"key down":    PayloadKey{PayloadHeader: PayloadHeader{Event: OP_KEY_DOWN, Length: 8}, Key: 0x61},
		"button down": PayloadKey{PayloadHeader: PayloadHeader{Event: OP_KEY_DOWN, Length: 8}, Key: 1},
	}

	for _, canHost := range []bool{false, true} {
		for name, input := range inputs {
			t.Run(name, func(t *testing.T) {
				sessions := session.New(&config.Session{ImplicitHosting: true})
				sess, _, err := sessions.Create("member", types.MemberProfile{CanHost: canHost})
				if err != nil {
					t.Fatalf("create session: %v", err)
				}
				desktop := &recordingDesktop{}
				manager := &WebRTCManagerCtx{desktop: desktop}

				if err := manager.handleLegacy(zerolog.Nop(), encodePayload(t, binary.LittleEndian, input), sess); err != nil {
					t.Fatalf("handleLegacy: %v", err)
				}

				if canHost && len(desktop.calls) != 1 {
					t.Errorf("can host: desktop calls = %v, want one", desktop.calls)
				}
				if !canHost && len(desktop.calls) != 0 {
					t.Errorf("cannot host: desktop calls = %v, want none", desktop.calls)
				}
			})
		}
	}
}

type keyNoticeSession struct {
	types.Session
	rejections int
}

func (*keyNoticeSession) IsHost() bool         { return true }
func (*keyNoticeSession) LegacyIsHost() bool   { return true }
func (s *keyNoticeSession) NotifyKeyRejected() { s.rejections++ }

func TestKeyRejectionNotifiesSender(t *testing.T) {
	for _, tc := range []struct {
		name     string
		down, up uint8
	}{
		{"legacy", OP_KEY_DOWN, OP_KEY_UP},
		{"current", payload.OP_KEY_DOWN, payload.OP_KEY_UP},
	} {
		t.Run(tc.name, func(t *testing.T) {
			desktop := &recordingDesktop{keyErr: fmt.Errorf("%w: keymap unavailable", types.ErrKeyNotSent)}
			manager := &WebRTCManagerCtx{desktop: desktop}
			sess := &keyNoticeSession{}
			var logs bytes.Buffer
			logger := zerolog.New(&logs)
			const sym = 0x0100ac00
			send := func(op uint8) {
				t.Helper()
				var err error
				if tc.name == "legacy" {
					data := encodePayload(t, binary.LittleEndian, PayloadKey{PayloadHeader{op, 8}, sym})
					err = manager.handleLegacy(logger, data, sess)
				} else {
					data := encodePayload(t, binary.BigEndian, struct {
						payload.Header
						payload.Key
					}{
						payload.Header{Event: op, Length: 4}, payload.Key{Key: sym},
					})
					err = manager.handle(logger, data, nil, sess)
				}
				if err != nil {
					t.Fatal(err)
				}
			}
			send(tc.down)
			send(tc.up) // no second notification
			desktop.keyErr = errors.New("debounced key")
			send(tc.down)
			desktop.keyErr = nil
			send(tc.down)
			if strings.Contains(logs.String(), fmt.Sprint(sym)) || strings.Contains(logs.String(), fmt.Sprintf("%#x", sym)) {
				t.Error("logged a keyboard input value")
			}
			if sess.rejections != 1 {
				t.Errorf("sender received %d key rejections, want one", sess.rejections)
			}
			if !slices.Equal(desktop.calls, []string{"KeyDown", "KeyUp", "KeyDown", "KeyDown"}) {
				t.Errorf("unexpected desktop calls: %v", desktop.calls)
			}
		})
	}
}
