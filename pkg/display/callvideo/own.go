package callvideo

import (
	"log/slog"
	"sync"

	"github.com/ygelfand/libcountertop/pkg/camera/camerafeed"
	camerasession "github.com/ygelfand/libcountertop/pkg/camera/session"
	display "github.com/ygelfand/libcountertop/pkg/display/geometry"
	"github.com/ygelfand/libcountertop/pkg/display/surface"
	"github.com/ygelfand/libcountertop/pkg/media/call"
	"github.com/ygelfand/libcountertop/pkg/runtime/safe"
)

// own shows the camera from small pictures the camera helper draws for the panel.
type own struct {
	display  Display
	sessions *camerasession.Hub
	id       uint32
	z        int
	box      func(vw, vh int) display.Rect

	workers sync.WaitGroup
	mu      sync.Mutex
	size    Size
	hidden  bool
	closed  bool
	at      display.Rect
	turned  display.Orientation
	helper  *surface.Client
	release func()
	frames  uint64
	failed  error
}

func (o *own) stats() call.LayerStats {
	o.mu.Lock()
	defer o.mu.Unlock()
	return call.LayerStats{
		Open:   o.helper != nil,
		Width:  o.at.W,
		Height: o.at.H,
		Frames: o.frames,
		Shown:  o.frames,
		Failed: o.failed,
	}
}

func (o *own) update(size Size, hidden bool) {
	o.mu.Lock()
	defer o.mu.Unlock()
	o.size, o.hidden = size, hidden
	o.settle()
}

func (o *own) reorient() {
	o.mu.Lock()
	defer o.mu.Unlock()
	o.settle()
}

func (o *own) close() {
	o.mu.Lock()
	o.closed = true
	o.settle()
	o.mu.Unlock()
	o.workers.Wait()
}

func (o *own) settle() {
	turned := o.display.Orientation()
	var at display.Rect
	if !o.closed && !o.hidden && o.size.Width > 0 && o.size.Height > 0 {
		fw, fh := o.display.Native()
		vw, vh := turned.Size(fw, fh)
		at = turned.Panel(fw, fh, fit(o.box(vw, vh), o.size.Width, o.size.Height))
	}
	if at == o.at && turned == o.turned {
		return
	}
	if o.release != nil {
		o.release()
		o.release = nil
	}
	o.drop()
	o.at, o.turned = at, turned
	if at.W <= 0 || at.H <= 0 {
		return
	}
	frames, release := o.sessions.Own(camerafeed.OwnPicture{
		Width:    at.W,
		Height:   at.H,
		Quarters: int(turned) / 90,
	})
	o.release = release
	o.workers.Add(1)
	safe.Go("call own picture", func() {
		defer o.workers.Done()
		for f := range frames {
			o.show(f)
			f.Release()
		}
	})
}

func (o *own) show(f camerafeed.Frame) {
	c := o.display.Helper()
	if c == nil {
		return
	}
	o.mu.Lock()
	defer o.mu.Unlock()
	if f.Width != o.at.W || f.Height != o.at.H {
		return
	}
	if o.helper != c {
		if _, err := c.Create(
			o.id,
			o.at.X,
			o.at.Y,
			o.at.W,
			o.at.H,
			o.z,
			surface.Opaque,
		); err != nil {
			o.fail(err)
			return
		}
		o.helper = c
	}
	if err := c.Fill(o.id, f.Data); err != nil {
		o.fail(err)
		o.drop()
		return
	}
	o.frames++
	o.failed = nil
}

func (o *own) fail(err error) {
	if o.failed == nil {
		slog.Warn("call own picture", "err", err)
	}
	o.failed = err
}

func (o *own) drop() {
	if o.helper != nil {
		_ = o.helper.Destroy(o.id)
		o.helper = nil
	}
}
