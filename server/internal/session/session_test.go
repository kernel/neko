package session

import (
	"testing"
	"testing/synctest"
	"time"

	"github.com/m1k1o/neko/server/internal/config"
	"github.com/m1k1o/neko/server/pkg/types"
	"github.com/m1k1o/neko/server/pkg/types/event"
)

type warningPeer struct {
	types.WebSocketPeer
	writes  chan string
	unblock chan struct{}
}

func (p *warningPeer) Send(evt string, _ any) {
	p.writes <- evt
	<-p.unblock
}

func (p *warningPeer) Destroy(string) {}

func TestKeyRejectionBursts(t *testing.T) {
	synctest.Test(t, func(t *testing.T) {
		peer := &warningPeer{writes: make(chan string, 20), unblock: make(chan struct{})}
		s := &SessionCtx{websocketPeer: peer}
		s.NotifyKeyRejected()
		synctest.Wait()
		if evt := <-peer.writes; evt != event.CONTROL_KEY_REJECTED {
			t.Fatalf("sender event = %q", evt)
		}
		// The first write is still blocked, even past the quiet period.
		time.Sleep(2 * keyWarningQuietPeriod)
		for range 10 {
			s.NotifyKeyRejected()
		}
		synctest.Wait()
		if len(peer.writes) != 0 {
			t.Fatal("queued another warning behind a blocked write")
		}
		close(peer.unblock)
		synctest.Wait()
		for range 5 {
			time.Sleep(keyWarningQuietPeriod / 2)
			s.NotifyKeyRejected()
		}
		synctest.Wait()
		if len(peer.writes) != 0 {
			t.Fatal("sent another dialog in the same burst")
		}
		time.Sleep(keyWarningQuietPeriod)
		s.NotifyKeyRejected()
		synctest.Wait()
		if len(peer.writes) != 1 {
			t.Fatal("expected a new warning after a quiet period")
		}
	})
}

func TestKeyRejectionsStayWithTheirPeer(t *testing.T) {
	synctest.Test(t, func(t *testing.T) {
		manager := New(&config.Session{})
		old := &warningPeer{writes: make(chan string, 2), unblock: make(chan struct{})}
		current := &warningPeer{writes: make(chan string, 2), unblock: make(chan struct{})}
		s := &SessionCtx{manager: manager, websocketPeer: old}
		s.NotifyKeyRejected()
		s.ConnectWebSocketPeer(current)
		s.NotifyKeyRejected()
		synctest.Wait()
		if len(old.writes) != 1 || len(current.writes) != 1 {
			t.Fatal("replacement peer inherited or suppressed a warning")
		}
		close(old.unblock)
		synctest.Wait()
		time.Sleep(2 * keyWarningQuietPeriod)
		s.NotifyKeyRejected()
		synctest.Wait()
		if len(current.writes) != 1 {
			t.Fatal("old completion cleared the current peer's pending warning")
		}
		close(current.unblock)
	})
}

func TestLegacyIsHost(t *testing.T) {
	tests := []struct {
		name            string
		implicitHosting bool
		canHost         bool
		setHost         bool
		want            bool
	}{
		{name: "implicit hosting, can host", implicitHosting: true, canHost: true, want: true},
		{name: "implicit hosting, cannot host", implicitHosting: true, canHost: false, want: false},
		{name: "explicit hosting, host", canHost: true, setHost: true, want: true},
		{name: "explicit hosting, not host", canHost: true, want: false},
		{name: "explicit hosting, cannot host", canHost: false, want: false},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			manager := New(&config.Session{ImplicitHosting: tt.implicitHosting})
			session, _, err := manager.Create("member", types.MemberProfile{CanHost: tt.canHost})
			if err != nil {
				t.Fatalf("create session: %v", err)
			}
			if tt.setHost {
				session.SetAsHost()
			}

			if got := session.LegacyIsHost(); got != tt.want {
				t.Errorf("LegacyIsHost() = %v, want %v", got, tt.want)
			}
		})
	}
}
