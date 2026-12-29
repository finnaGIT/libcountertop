package urlplayer

import (
	"bufio"
	"encoding/binary"
	"errors"
)

const (
	syncWindow = 64 << 10
	headReach  = 4 + 32 + 18
)

var (
	mpeg1Layer3 = [16]int{0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0}
	mpeg2Layer3 = [16]int{0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0}
	mp3Rates    = [4][3]int{{11025, 12000, 8000}, {}, {22050, 24000, 16000}, {44100, 48000, 32000}}
)

func mp3FrameLen(h []byte) int {
	if len(h) < 4 || h[0] != 0xff || h[1]&0xe0 != 0xe0 || (h[1]>>1)&3 != 1 {
		return 0
	}
	version, bitrate, rate := (h[1]>>3)&3, int(h[2]>>4), int(h[2]>>2)&3
	if version == 1 || bitrate == 0 || bitrate == 15 || rate == 3 {
		return 0
	}
	pad := int(h[2]>>1) & 1
	if version == 3 {
		return 144*mpeg1Layer3[bitrate]*1000/mp3Rates[version][rate] + pad
	}
	return 72*mpeg2Layer3[bitrate]*1000/mp3Rates[version][rate] + pad
}

func mp3Sync(r *bufio.Reader) error {
	for range syncWindow {
		h, err := r.Peek(4)
		if err != nil {
			return err
		}
		if n := mp3FrameLen(h); n > 0 {
			if next, err := r.Peek(n + 4); err == nil && mp3FrameLen(next[n:]) > 0 {
				return nil
			}
		}
		if _, err := r.Discard(1); err != nil {
			return err
		}
	}
	return errors.New("urlplayer: mp3: no frame sync")
}

// mp3Average is the bytes per second by the first frame's Xing, Info or VBRI header, or 0 without one.
func mp3Average(frame []byte) int64 {
	version, mono := (frame[1]>>3)&3, frame[3]>>6 == 3
	samples, side := int64(1152), 32
	switch {
	case version == 3 && mono:
		side = 17
	case version != 3 && mono:
		samples, side = 576, 9
	case version != 3:
		samples, side = 576, 17
	}
	word := binary.BigEndian.Uint32
	var frames, size int64
	xing, vbri := frame[4+side:], frame[4+32:]
	switch {
	case string(xing[:4]) == "Xing", string(xing[:4]) == "Info":
		if word(xing[4:])&3 == 3 {
			frames, size = int64(word(xing[8:])), int64(word(xing[12:]))
		}
	case string(vbri[:4]) == "VBRI":
		size, frames = int64(word(vbri[10:])), int64(word(vbri[14:]))
	}
	if frames == 0 {
		return 0
	}
	return size * int64(mp3Rates[version][(frame[2]>>2)&3]) / (frames * samples)
}

// mp3Pace reads past the ID3 tag and leaves r at the first frame.
func mp3Pace(r *bufio.Reader) (tag, bytesPerSecond int64) {
	head, err := r.Peek(10)
	if err != nil {
		return 0, 0
	}
	if string(head[:3]) == "ID3" {
		tag = 10 + (int64(head[6]&0x7f)<<21 | int64(head[7]&0x7f)<<14 |
			int64(head[8]&0x7f)<<7 | int64(head[9]&0x7f))
		if head[5]&0x10 != 0 {
			tag += 10
		}
		if _, err := r.Discard(int(tag)); err != nil {
			return tag, 0
		}
	}
	h, err := r.Peek(headReach)
	if err != nil || mp3FrameLen(h) == 0 {
		return tag, 0
	}
	if average := mp3Average(h); average > 0 {
		return tag, average
	}
	table := mpeg2Layer3
	if (h[1]>>3)&3 == 3 {
		table = mpeg1Layer3
	}
	return tag, int64(table[h[2]>>4]) * 1000 / 8
}
