package urlplayer

import (
	"context"
	"encoding/binary"
	"errors"
	"io"
	"net/http"
	"testing"
)

func TestTheEndOfAnMP4IsKnownWithoutReadingUpToIt(t *testing.T) {
	const payload = 6 << 20
	body := append(binary.BigEndian.AppendUint32(nil, 16), "ftypisom\x00\x00\x00\x00"...)
	body = append(binary.BigEndian.AppendUint32(body, 8+payload), "mdat"...)
	body = append(body, make([]byte, payload)...)

	s, err := open(context.Background(), http.DefaultClient, serve(t, "video/mp4", body, true), 0)
	if err != nil {
		t.Fatal(err)
	}
	defer s.body.Close()
	f, err := readMP4(s.ranged)
	if err != nil {
		t.Fatal(err)
	}
	before, _ := s.ranged.Seek(0, io.SeekCurrent)

	if _, err := f.Seek(int64(len(body)), io.SeekStart); err != nil {
		t.Fatal(err)
	}
	if n, err := f.Read(make([]byte, 8)); n != 0 || !errors.Is(err, io.EOF) {
		t.Fatalf("reading at the end gave %d bytes and %v, want the end of the file", n, err)
	}
	if after, _ := s.ranged.Seek(0, io.SeekCurrent); after != before {
		t.Errorf("read on from %d to %d to find the end", before, after)
	}

	last := make([]byte, 8)
	if n, err := f.ReadAt(
		last,
		int64(len(body)-4),
	); n != 4 ||
		!errors.Is(err, io.ErrUnexpectedEOF) {
		t.Errorf("reading across the end gave %d bytes and %v, want the last 4", n, err)
	}
}
