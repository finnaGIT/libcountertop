package urlplayer

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"net/http"
	"net/http/httptest"
	"os"
	"sync/atomic"
	"testing"
	"time"

	"github.com/ygelfand/libcountertop/pkg/media/cast"
)

func TestAReplacedTrackCannotPauseItsSuccessor(t *testing.T) {
	url := serve(t, "audio/wav", wavFile(outRate, ramp(outRate)), true)
	out := &fakeOutput{}
	p := New(Options{Output: out})
	if err := p.Load(cast.Media{ContentID: url}, 0, true); err != nil {
		t.Fatal(err)
	}
	out.wait(t, "play")
	old := out.last()
	if err := p.Seek(300 * time.Millisecond); err != nil {
		t.Fatal(err)
	}
	out.wait(t, "play handoff play")
	old.Pause()
	old.Stop()
	if got, want := out.calls(), "play handoff play"; got != want {
		t.Fatalf("output saw %q after the old track's controls, want %q", got, want)
	}
	if _, paused := p.cur, p.paused; paused {
		t.Fatal("the player thinks it is paused")
	}
}

func TestMP3PaceReadsTheTagAndBitrate(t *testing.T) {
	var b bytes.Buffer
	b.Write([]byte{'I', 'D', '3', 4, 0, 0, 0, 0, 0x01, 0x39})
	b.Write(make([]byte, 128+57))
	b.Write([]byte{0xff, 0xfb, 0x90, 0x64})
	b.Write(make([]byte, 64))
	tag, pace := mp3Pace(bufio.NewReader(&b))
	if tag != 195 || pace != 16000 {
		t.Fatalf("tag %d, pace %d bytes/s; want 195 and 16000 (128 kb/s)", tag, pace)
	}
}

func TestMP3PaceIsTheAverageTheHeaderGives(t *testing.T) {
	const frames, size = 1000, 500_000
	for _, c := range []struct {
		name   string
		head   []byte
		at     int
		fields string
		words  []uint32
		want   int64
	}{
		{"xing stereo", []byte{0xff, 0xfb, 0x90, 0x00}, 36, "Xing", []uint32{3, frames, size}, 19140},
		{"info mono", []byte{0xff, 0xfb, 0x90, 0xc0}, 21, "Info", []uint32{3, frames, size}, 19140},
		{"xing mpeg 2", []byte{0xff, 0xf3, 0x90, 0x00}, 21, "Xing", []uint32{3, frames, size}, 19140},
		{"xing mpeg 2 mono", []byte{0xff, 0xf3, 0x90, 0xc0}, 13, "Xing", []uint32{3, frames, size}, 19140},
		{"xing without a size", []byte{0xff, 0xfb, 0x90, 0x00}, 36, "Xing", []uint32{1, frames, size}, 16000},
		{"vbri", []byte{0xff, 0xfb, 0x90, 0x00}, 36, "VBRI\x00\x01\x00\x00\x00\x00", []uint32{size, frames}, 19140},
	} {
		body := make([]byte, 200)
		copy(body, c.head)
		b := append(body[:c.at:c.at], c.fields...)
		for _, w := range c.words {
			b = binary.BigEndian.AppendUint32(b, w)
		}
		copy(body, b)
		if _, pace := mp3Pace(bufio.NewReader(bytes.NewReader(body))); pace != c.want {
			t.Errorf("%s: %d bytes/s, want %d", c.name, pace, c.want)
		}
	}
}

func TestMP3SyncFindsTheNextFrameFromMidStream(t *testing.T) {
	body, err := os.ReadFile("../pcm/testdata/tone.mp3")
	if err != nil {
		t.Fatal(err)
	}
	first := -1
	for i := range len(body) - 4 {
		if n := mp3FrameLen(body[i:]); n > 0 && i+n+4 <= len(body) && mp3FrameLen(body[i+n:]) > 0 {
			first = i
			break
		}
	}
	if first < 0 {
		t.Fatal("no frame in the fixture")
	}
	next := first + mp3FrameLen(body[first:])
	r := bufio.NewReader(bytes.NewReader(body[first+7:]))
	if err := mp3Sync(r); err != nil {
		t.Fatal(err)
	}
	head, _ := r.Peek(4)
	if !bytes.Equal(head, body[next:next+4]) {
		t.Fatalf("synced to % x, want the frame at %d (% x)", head, next, body[next:next+4])
	}
}

func TestMP3StartsPartwayBehindATagLargerThanTheBuffer(t *testing.T) {
	tone, err := os.ReadFile("../pcm/testdata/tone.mp3")
	if err != nil {
		t.Fatal(err)
	}
	first := 0
	for mp3FrameLen(tone[first:]) == 0 {
		first++
	}
	size := buffered + 4096
	body := []byte{
		'I',
		'D',
		'3',
		4,
		0,
		0,
		0,
		byte(size >> 14),
		byte(size>>7) & 0x7f,
		byte(size) & 0x7f,
	}
	body = append(body, make([]byte, size)...)
	body = append(body, bytes.Repeat(tone[first:], 10)...)

	var asked atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		asked.Add(1)
		w.Header().Set("Content-Type", "audio/mpeg")
		http.ServeContent(w, r, "", time.Time{}, bytes.NewReader(body))
	}))
	defer srv.Close()

	tr := newTrack(
		srv.URL,
		time.Second,
		func(int) func([]int16) []int16 { return func(p []int16) []int16 { return p } },
	)
	if err := tr.ensure(); err != nil {
		t.Fatal(err)
	}
	if tr.drop != 0 {
		t.Fatalf("decodes %d samples from the beginning first", tr.drop)
	}
	if got := readAll(t, tr); len(got) == 0 {
		t.Fatal("nothing played from there")
	}
	if n := asked.Load(); n != 2 {
		t.Fatalf(
			"asked the server %d times, want 2: the probe and the start, which has the spot",
			n,
		)
	}
}

func TestMP3PaceGivesUpOnAnUnknownHeader(t *testing.T) {
	if tag, pace := mp3Pace(
		bufio.NewReader(bytes.NewReader([]byte("not an mp3 at all"))),
	); pace != 0 {
		t.Fatalf("tag %d, pace %d for garbage", tag, pace)
	}
}
