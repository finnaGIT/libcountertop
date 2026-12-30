//go:build !linux

package rtc

import "net"

func setReceiveBuffer(conn *net.UDPConn, size int) error { return conn.SetReadBuffer(size) }
