package rtc

import (
	"net"

	"golang.org/x/sys/unix"
)

// Only root may go past net.core.rmem_max.
func setReceiveBuffer(conn *net.UDPConn, size int) error {
	raw, err := conn.SyscallConn()
	if err != nil {
		return err
	}
	var forced error
	if err := raw.Control(func(fd uintptr) {
		forced = unix.SetsockoptInt(int(fd), unix.SOL_SOCKET, unix.SO_RCVBUFFORCE, size)
	}); err != nil {
		return err
	}
	if forced != nil {
		return conn.SetReadBuffer(size)
	}
	return nil
}
