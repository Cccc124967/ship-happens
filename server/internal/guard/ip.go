package guard

import (
	"net/http"
	"net/netip"
)

func PeerIP(remote string) (netip.Addr, error) {
	peer, err := netip.ParseAddrPort(remote)
	if err != nil {
		return netip.Addr{}, err
	}
	return peer.Addr().Unmap(), nil
}

func (g *Guard) Resolve(r *http.Request) (netip.Addr, *Decision) {
	peer, err := PeerIP(r.RemoteAddr)
	if err != nil {
		return netip.Addr{}, &Decision{Status: 403, Code: "untrusted_source", Message: "untrusted request source"}
	}
	if peer.IsLoopback() {
		return netip.MustParseAddr("127.0.0.1"), nil
	}
	trusted := false
	for _, prefix := range g.cfg.TrustedProxies {
		if prefix.Contains(peer) {
			trusted = true
			break
		}
	}
	if !trusted {
		return netip.Addr{}, &Decision{Status: 403, Code: "untrusted_source", Message: "untrusted request source"}
	}
	headers := r.Header.Values("X-Real-IP")
	if len(headers) == 1 {
		ip, err := netip.ParseAddr(headers[0])
		if err == nil && ip.Zone() == "" && !ip.IsUnspecified() && !ip.IsMulticast() {
			return ip.Unmap(), nil
		}
	}
	return netip.Addr{}, &Decision{Status: 400, Code: "invalid_client_ip", Message: "one valid X-Real-IP header required"}
}
