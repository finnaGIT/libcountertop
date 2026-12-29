package webreceiver

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"net/http"
	"testing"
	"testing/synctest"
	"time"

	"github.com/ygelfand/libcountertop/pkg/media/urlplayer"
)

type lateServer struct {
	after time.Duration
	err   error
}

func (s lateServer) RoundTrip(req *http.Request) (*http.Response, error) {
	select {
	case <-time.After(s.after):
	case <-req.Context().Done():
		return nil, req.Context().Err()
	}
	if s.err != nil {
		return nil, s.err
	}
	wav := []byte("RIFF\x00\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x02\x00")
	wav = binary.LittleEndian.AppendUint32(wav, 48000)
	wav = binary.LittleEndian.AppendUint32(wav, 48000*4)
	wav = append(wav, "\x04\x00\x10\x00data"...)
	wav = binary.LittleEndian.AppendUint32(wav, 4800)
	wav = append(wav, make([]byte, 4800)...)
	return &http.Response{
		StatusCode:    http.StatusOK,
		Header:        http.Header{"Content-Type": {"audio/wav"}},
		Body:          io.NopCloser(bytes.NewReader(wav)),
		ContentLength: int64(len(wav)),
		Request:       req,
	}, nil
}

type tellingOutput struct {
	quietOutput
	failed func(error)
}

func (o tellingOutput) Failed(err error) { o.failed(err) }

func TestTheWaitForAVideoLastsUntilItOpensFailsOrStops(t *testing.T) {
	for _, c := range []struct {
		name   string
		server lateServer
		stop   time.Duration
		over   time.Duration
		opens  bool
	}{
		{"opens after 40 s", lateServer{after: 40 * time.Second}, 0, 40 * time.Second, true},
		{"fails after 5 s", lateServer{after: 5 * time.Second, err: errors.New("refused")}, 0, 5 * time.Second, false},
		{"stopped after 5 s", lateServer{after: time.Hour}, 5 * time.Second, 5 * time.Second, false},
	} {
		t.Run(c.name, func(t *testing.T) {
			synctest.Test(t, func(t *testing.T) {
				r := &Receiver{}
				r.media = &bridge{r: r}
				r.player = urlplayer.New(urlplayer.Options{
					Output: tellingOutput{failed: r.media.failed},
					HTTP:   &http.Client{Transport: c.server},
				})
				defer func() {
					r.media.handle(order{Op: "stop"}, nil)
					time.Sleep(2 * openCheck)
					synctest.Wait()
				}()

				began := time.Now()
				r.media.handle(order{Op: "load", URL: "http://example.com/a.wav"}, nil)
				load := r.media.loads
				waited := make(chan time.Duration, 1)
				go func() {
					r.media.opened(load)
					waited <- time.Since(began)
				}()
				if c.stop > 0 {
					time.Sleep(c.stop)
					r.media.handle(order{Op: "stop"}, nil)
				}
				if got := <-waited; got < c.over || got > c.over+2*openCheck {
					t.Errorf("waited %v, want about %v", got, c.over)
				}
				if _, ok := r.player.Shown(); ok != c.opens {
					t.Errorf("the video is open: %v, want %v", ok, c.opens)
				}
			})
		})
	}
}
