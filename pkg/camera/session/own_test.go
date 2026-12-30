package session

import (
	"bytes"
	"testing"
	"time"

	"github.com/ygelfand/libcountertop/pkg/camera/camerafeed"
	"github.com/ygelfand/libcountertop/pkg/display/geometry"
)

var small = camerafeed.OwnPicture{Width: 4, Height: 2, Quarters: 1}

func ownHub(t *testing.T, blocked func() Block) (*Hub, func() *fakeTransport) {
	t.Helper()
	var opened []*fakeTransport
	h := New(Options{
		Snapshot: func() Snapshot {
			return Snapshot{Config: camerafeed.Config{Width: 640, Height: 480}, Key: "one"}
		},
		Open: func(camerafeed.Config) (Transport, error) {
			opened = append(opened, fakeStream())
			return opened[len(opened)-1], nil
		},
		Blocked: blocked,
		Card: func(w, h int, _ Block) []byte {
			out := make([]byte, w*h)
			for i := range out {
				out[i] = byte(16 + i)
			}
			return out
		},
		Poll: time.Hour,
	})
	t.Cleanup(h.Close)
	return h, func() *fakeTransport { return opened[len(opened)-1] }
}

func next(t *testing.T, frames <-chan camerafeed.Frame) camerafeed.Frame {
	t.Helper()
	select {
	case f := <-frames:
		return f
	case <-time.After(2 * time.Second):
		t.Fatal("no own picture came")
	}
	return camerafeed.Frame{}
}

func TestTheOwnPictureIsAskedForAgainWhenTheCameraReopens(t *testing.T) {
	h, last := ownHub(t, nil)
	s, watched, err := h.Join(0)
	if err != nil {
		t.Fatal(err)
	}
	frames, release := h.Own(small)
	first := last()
	if got := first.own.Load(); got == nil || *got != small {
		t.Fatalf("asked for %v", got)
	}
	want := []byte{1, 2, 3}
	first.frames <- camerafeed.Frame{Own: true, Width: 9, Height: 9}
	first.frames <- camerafeed.Frame{Own: true, Width: 4, Height: 2, Data: want}
	if got := next(t, frames); !bytes.Equal(got.Data, want) {
		t.Errorf("showed %v, want the picture of the size asked for", got.Data)
	}

	_ = first.Close()
	<-s.Done()
	h.Leave(s, watched)
	if _, _, err := h.Join(0); err != nil {
		t.Fatal(err)
	}
	second := last()
	if second == first {
		t.Fatal("the camera was not reopened")
	}
	if got := second.own.Load(); got == nil || *got != small {
		t.Errorf("the reopened camera was asked for %v", got)
	}
	release()
	if got := second.own.Load(); *got != (camerafeed.OwnPicture{}) {
		t.Errorf("after letting go the camera still draws %v", *got)
	}
	if _, open := <-frames; open {
		t.Error("the pictures did not end")
	}
}

func TestTheCardTakesTheOwnPicturesPlace(t *testing.T) {
	h, _ := ownHub(t, func() Block { return Muted })
	frames, release := h.Own(small)
	defer release()
	if _, _, err := h.JoinOrCard(0); err != nil {
		t.Fatal(err)
	}
	if got := next(t, frames); got.Width != 4 || got.Height != 2 || len(got.Data) != 4*2*4 {
		t.Errorf("the card is %dx%d in %d bytes", got.Width, got.Height, len(got.Data))
	}
}

func TestTheCardIsTurnedLikeThePanel(t *testing.T) {
	h, _ := ownHub(t, func() Block { return Muted })
	const pw, ph = 5, 3
	for quarters := range 4 {
		o := geometry.Orientation(quarters * 90)
		h.own = camerafeed.OwnPicture{Width: pw, Height: ph, Quarters: quarters}
		got := h.cardOwn(Muted)
		vw, vh := o.Size(pw, ph)
		card := h.options.Card(vw, vh, Muted)
		for vy := range vh {
			for vx := range vw {
				x, y := o.Project(pw, ph, vx, vy)
				want := byte((int(card[vy*vw+vx]) - 16) * 255 / 219)
				if at := (y*pw + x) * 4; got.Data[at] != want || got.Data[at+3] != 0xff {
					t.Fatalf("turned %s: %d,%d is %v, want %d", o, vx, vy, got.Data[at:at+4], want)
				}
			}
		}
	}
}
