package playerview

import (
	"bytes"
	"image"
	"log/slog"
	"sync"

	gogui "github.com/go-gui-org/go-gui/gui"
	xdraw "golang.org/x/image/draw"

	"github.com/ygelfand/libcountertop/pkg/display/ui"
	"github.com/ygelfand/libcountertop/pkg/media/picture"
)

type largeCover struct {
	mu   sync.Mutex
	id   uint64
	side int
	img  *ui.Image
}

func (c *largeCover) picture(raw []byte, id uint64, side int) *ui.Image {
	c.mu.Lock()
	defer c.mu.Unlock()
	if len(raw) == 0 {
		c.release()
		return nil
	}
	if id == c.id && side == c.side {
		return c.img
	}
	c.release()
	img, err := decodeCover(raw, side)
	if err != nil {
		slog.Warn("a cover would not decode", "bytes", len(raw), "err", err)
	}
	c.id, c.side, c.img = id, side, img
	return img
}

// decodeCover decodes raw with its shorter side at most side pixels.
func decodeCover(raw []byte, side int) (*ui.Image, error) {
	cfg, _, err := image.DecodeConfig(bytes.NewReader(raw))
	if err != nil {
		return nil, err
	}
	size := image.Pt(cfg.Width, cfg.Height)
	if short := min(size.X, size.Y); short > side {
		size = image.Pt(max(size.X*side/short, 1), max(size.Y*side/short, 1))
	}
	img, err := picture.Decode(raw, size, picture.Smooth)
	if err != nil {
		return nil, err
	}
	out := image.NewRGBA(image.Rectangle{Max: size})
	xdraw.CatmullRom.Scale(out, out.Rect, img, img.Bounds(), xdraw.Src, nil)
	return ui.FromRGBA(out), nil
}

func (c *largeCover) release() {
	if c.img != nil {
		for _, kind := range []string{stillKind, squaredKind, backdropKind} {
			gogui.DropImage(imageKey(kind, c.img))
		}
	}
	c.id, c.side, c.img = 0, 0, nil
}
