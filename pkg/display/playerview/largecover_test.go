package playerview

import (
	"bytes"
	"image"
	"image/png"
	"testing"

	gogui "github.com/go-gui-org/go-gui/gui"
)

func TestOnlyTheShownLargeCoverIsKept(t *testing.T) {
	var c largeCover
	first := c.picture(jpegCover(t, 64, 64), 101, 64)
	if first == nil {
		t.Fatal("the cover did not decode")
	}
	if again := c.picture(jpegCover(t, 64, 64), 101, 64); again != first {
		t.Error("the same cover was decoded again")
	}
	square := Squared(first)
	backdrop := Backdrop(first)

	if next := c.picture(jpegCover(t, 32, 32), 102, 64); next == nil || next == first {
		t.Fatal("the next track's cover did not replace the last one")
	}
	for _, src := range []string{square, backdrop} {
		if _, ok := gogui.LookupImage(src); ok {
			t.Errorf("%s is still registered after the cover changed", src)
		}
	}

	if c.picture(nil, 0, 64) != nil || c.img != nil {
		t.Error("a cover is still kept with nothing playing")
	}
}

func TestAHugeCoverIsKeptAtTheSizeEachScreenDraws(t *testing.T) {
	var huge bytes.Buffer
	enc := png.Encoder{CompressionLevel: png.BestSpeed}
	if err := enc.Encode(&huge, image.NewGray(image.Rect(0, 0, 3000, 3000))); err != nil {
		t.Fatal(err)
	}
	for _, screen := range []struct{ long, short, side int }{
		{800, 480, 304},
		{960, 480, 375},
		{1024, 600, 391},
		{1280, 800, 484},
		{1920, 1200, 725},
	} {
		var c largeCover
		flat := c.picture(huge.Bytes(), 201, largestCover(screen.long, screen.short))
		if flat == nil {
			t.Fatalf("%dx%d: the cover did not decode", screen.long, screen.short)
		}
		if w, h := flat.Size(); w != screen.side || h != screen.side {
			t.Errorf("%dx%d: kept at %dx%d, want %d", screen.long, screen.short, w, h, screen.side)
		}
		if up := c.picture(huge.Bytes(), 201, largestCover(screen.short, screen.long)); up != flat {
			t.Errorf("%dx%d: turning the screen decoded the cover again", screen.long, screen.short)
		}
		square, backdrop := Squared(flat), Backdrop(flat)
		for _, src := range []string{square, backdrop} {
			if _, ok := gogui.LookupImage(src); !ok {
				t.Errorf("%dx%d: %s was pushed out", screen.long, screen.short, src)
			}
		}
		c.picture(nil, 0, 0)
	}
}

func TestACoverShrinksByItsShorterSideAndNeverGrows(t *testing.T) {
	for _, c := range []struct{ w, h, wantW, wantH int }{
		{1600, 900, 533, 300},
		{900, 1600, 300, 533},
		{200, 100, 200, 100},
	} {
		img, err := decodeCover(jpegCover(t, c.w, c.h), 300)
		if err != nil {
			t.Fatal(err)
		}
		if w, h := img.Size(); w != c.wantW || h != c.wantH {
			t.Errorf("%dx%d became %dx%d, want %dx%d", c.w, c.h, w, h, c.wantW, c.wantH)
		}
	}
}
