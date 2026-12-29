package fetch

import (
	"bytes"
	"context"
	"image"
	"image/png"
	"net/http"
	"net/http/httptest"
	"testing"
)

func TestPictureIsWholeOrRefused(t *testing.T) {
	var small bytes.Buffer
	if err := png.Encode(&small, image.NewRGBA(image.Rect(0, 0, 2, 2))); err != nil {
		t.Fatal(err)
	}
	for _, c := range []struct {
		name string
		size int
		ok   bool
	}{
		{"at the limit", pictureMost, true},
		{"over the limit", pictureMost + 1, false},
	} {
		t.Run(c.name, func(t *testing.T) {
			body := append(bytes.Clone(small.Bytes()), make([]byte, c.size-small.Len())...)
			srv := httptest.NewServer(
				http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
					_, _ = w.Write(body)
				}),
			)
			defer srv.Close()

			got, err := Picture(context.Background(), srv.URL)
			if (err == nil) != c.ok {
				t.Fatalf("Picture() error = %v, want ok %v", err, c.ok)
			}
			if c.ok && len(got) != c.size {
				t.Fatalf("got %d bytes, want %d", len(got), c.size)
			}
		})
	}
}
