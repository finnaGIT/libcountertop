package ksintercom

import (
	"context"
	"encoding/json"
	"io"
	"log/slog"
	"net/http"
	"time"

	"github.com/ygelfand/libcountertop/pkg/network/mdnswatch"
	"github.com/ygelfand/libcountertop/pkg/runtime/safe"
)

const (
	// Kiosks trust each other's answers this long, and take one question a second from a device.
	answerLife = 30 * time.Second
	askAgain   = time.Second
	askingBack = 1500 * time.Millisecond
)

// list is every kiosk announced now, with what it last answered.
func (x *exchange) list() []Kiosk {
	entries, me := x.entries(), x.self().ID
	x.mu.Lock()
	defer x.mu.Unlock()
	out := make([]Kiosk, 0, len(entries))
	for _, e := range entries {
		k, ok := parse(e)
		if !ok || k.ID == me {
			continue
		}
		k.Status, k.Port, k.Secure = Checking, k.admin, k.adminSecure
		if a, ok := x.answers[k.ID]; ok && a.Addr == k.Addr {
			k.Name, k.Status, k.asked = a.Name, a.Status, a.asked
			k.Port, k.Secure, k.Video = a.Port, a.Secure, a.Video
		}
		out = append(out, k)
	}
	return out
}

func (x *exchange) kiosk(id string) (Kiosk, bool) {
	for _, k := range x.list() {
		if k.ID == id {
			return k, true
		}
	}
	return Kiosk{}, false
}

// ask gets a kiosk's current answer; one being asked already is left as it is.
func (x *exchange) ask(ctx context.Context, k Kiosk) Kiosk {
	x.mu.Lock()
	if x.asking[k.ID] {
		x.mu.Unlock()
		return k
	}
	x.asking[k.ID] = true
	x.mu.Unlock()
	defer func() {
		x.mu.Lock()
		delete(x.asking, k.ID)
		x.mu.Unlock()
	}()

	id, status, err := x.identify(ctx, k)
	if ctx.Err() != nil {
		return k
	}
	got := k
	got.asked = time.Now()
	switch {
	case status == http.StatusTooManyRequests:
	case status == http.StatusNotFound:
		got.Status = Off
	case err != nil || status != http.StatusOK:
		got.Status = Unreachable
	default:
		got.Status, got.Video = x.standing(id), id.Video && x.calls.Video()
		if id.Endpoint.Port > 0 {
			got.Port, got.Secure = id.Endpoint.Port, id.Endpoint.TLS
		}
		if id.Name != "" {
			got.Name = id.Name
		}
	}
	x.mu.Lock()
	x.answers[k.ID] = got
	x.mu.Unlock()
	if got.Status != k.Status || got.Name != k.Name || got.Video != k.Video ||
		got.Secure != k.Secure {
		slog.Info("kiosk", "name", got.Name, "addr", got.Addr, "status", got.Status,
			"video", got.Video, "encrypted", got.Secure)
		x.calls.Refresh()
	}
	return got
}

// glance asks again the kiosks whose answers are old, for a list on screen.
func (x *exchange) glance(kiosks []Kiosk) {
	for _, k := range kiosks {
		x.mu.Lock()
		asking := x.asking[k.ID]
		x.mu.Unlock()
		if !asking && time.Since(k.asked) > answerLife {
			x.later(k)
		}
	}
}

func (x *exchange) later(k Kiosk) {
	safe.Go("kiosk ask", func() { x.ask(x.ctx, k) })
}

func (x *exchange) announced(e mdnswatch.Entry) {
	if k, ok := parse(e); ok {
		if k, ok = x.kiosk(k.ID); ok {
			x.later(k)
		}
	}
}

func (x *exchange) gone(e mdnswatch.Entry) {
	k, ok := parse(e)
	if !ok {
		return
	}
	x.mu.Lock()
	delete(x.answers, k.ID)
	x.mu.Unlock()
	x.calls.Refresh()
}

// matching is the encryption setting of the kiosk at host, asked now: a kiosk only calls devices that share its own.
func (x *exchange) matching(ctx context.Context, host string) bool {
	for _, k := range x.list() {
		if k.Addr != host {
			continue
		}
		if time.Since(k.asked) > askAgain {
			ctx, cancel := context.WithTimeout(ctx, askingBack)
			k = x.ask(ctx, k)
			cancel()
		}
		return k.Secure
	}
	return false
}

func (x *exchange) standing(id identity) Status {
	switch {
	case !id.Enabled:
		return Off
	case id.Key != x.sign.fingerprint():
		return DifferentKey
	case id.DND:
		return DoNotDisturb
	}
	return Ready
}

func (x *exchange) identify(ctx context.Context, k Kiosk) (identity, int, error) {
	var id identity
	ctx, cancel := context.WithTimeout(ctx, requestWait)
	defer cancel()
	req, err := http.NewRequestWithContext(
		ctx,
		http.MethodGet,
		scheme("http", k.adminSecure)+"://"+hostPort(k.Addr, k.admin)+"/api/intercom/identity",
		nil,
	)
	if err != nil {
		return id, 0, err
	}
	resp, err := client.Do(req)
	if err != nil {
		return id, 0, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return id, resp.StatusCode, nil
	}
	err = json.NewDecoder(io.LimitReader(resp.Body, bodyMost)).Decode(&id)
	return id, resp.StatusCode, err
}
