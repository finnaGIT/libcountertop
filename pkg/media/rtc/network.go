package rtc

import (
	"errors"
	"net"

	"github.com/pion/transport/v5"
	"github.com/pion/transport/v5/stdnet"
)

// Linux allocates twice the size asked for.
const receiveBuffer = 256 << 10

type network struct{ *stdnet.Net }

func newNetwork() (*network, error) {
	n, err := stdnet.NewNet()
	if err != nil {
		return nil, err
	}
	return &network{n}, nil
}

func (n *network) ListenUDP(kind string, local *net.UDPAddr) (transport.UDPConn, error) {
	conn, err := net.ListenUDP(kind, local)
	if err != nil {
		return nil, err
	}
	if err := setReceiveBuffer(conn, receiveBuffer); err != nil {
		return nil, errors.Join(err, conn.Close())
	}
	return conn, nil
}
