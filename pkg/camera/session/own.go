package session

import (
	"log/slog"

	"github.com/ygelfand/libcountertop/pkg/camera/camerafeed"
)

// Own delivers the camera, or the card in its place, as RGBA pictures already turned for the panel; one viewer at a time.
func (h *Hub) Own(p camerafeed.OwnPicture) (<-chan camerafeed.Frame, func()) {
	frames := make(chan camerafeed.Frame, 1)
	h.mu.Lock()
	defer h.mu.Unlock()
	h.own, h.owns = p, frames
	h.askOwn()
	return frames, func() {
		h.mu.Lock()
		defer h.mu.Unlock()
		close(frames)
		if h.owns != frames {
			return
		}
		h.own, h.owns = camerafeed.OwnPicture{}, nil
		if h.cur != nil {
			if err := h.cur.stream.Own(h.own); err != nil {
				h.retire(h.cur, err)
			}
		}
	}
}

func (h *Hub) askOwn() {
	switch {
	case h.owns == nil:
	case h.cur != nil:
		if err := h.cur.stream.Own(h.own); err != nil {
			slog.Debug("asking for the own picture failed", "err", err)
		}
	case h.card != nil:
		h.showOwn(h.cardOwn(h.card.block))
	}
}

func (h *Hub) showOwn(f camerafeed.Frame) {
	if h.owns == nil || f.Width != h.own.Width || f.Height != h.own.Height {
		f.Release()
		return
	}
	select {
	case old := <-h.owns:
		old.Release()
	default:
	}
	h.owns <- f
}

func (h *Hub) cardOwn(b Block) camerafeed.Frame {
	w, ht, q := h.own.Width, h.own.Height, h.own.Quarters
	vw, vh := w, ht
	if q%2 == 1 {
		vw, vh = ht, w
	}
	gray := h.options.Card(vw, vh, b)
	out := make([]byte, 0, w*ht*4)
	for y := range ht {
		for x := range w {
			u, v := x, y
			switch q {
			case 1:
				u, v = ht-1-y, x
			case 2:
				u, v = w-1-x, ht-1-y
			case 3:
				u, v = y, w-1-x
			}
			c := byte((int(gray[v*vw+u]) - 16) * 255 / 219)
			out = append(out, c, c, c, 0xff)
		}
	}
	return camerafeed.Frame{Data: out, Own: true, Width: w, Height: ht}
}
