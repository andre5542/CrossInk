// Run: copy parseMDNSQuery, readDNSName, encodeDNSName, buildMDNSAnswer and
// mdnsQuery from the relay's mdns.go into relayfuncs.go here, then `go run .`.
// Round-trips an lwIP-style mDNS query through the relay's own query parser
// and answer builder over real UDP, then applies lwIP dns_recv()'s checks.
package main

import (
	"encoding/binary"
	"fmt"
	"net"
	"os"
	"strings"
)

func lwipQuery(id uint16, host string) []byte {
	b := make([]byte, 12)
	binary.BigEndian.PutUint16(b[0:], id)
	b[2] = 0x01 // DNS_FLAG1_RD, as dns_send() sets
	binary.BigEndian.PutUint16(b[4:], 1)
	b = append(b, encodeDNSName(host)...)
	b = binary.BigEndian.AppendUint16(b, 1) // A
	return binary.BigEndian.AppendUint16(b, 1) // IN, no QU bit
}

func main() {
	host := "storyteller.local"
	answerIP := net.IPv4(192, 168, 43, 1)
	srv, _ := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	go func() {
		buf := make([]byte, 1500)
		n, src, _ := srv.ReadFromUDP(buf)
		q, ok := parseMDNSQuery(buf[:n], host)
		if !ok {
			fmt.Println("relay ignored the query")
			os.Exit(1)
		}
		legacy := src.Port != 5353
		srv.WriteToUDP(buildMDNSAnswer(q, host, answerIP, legacy), src)
	}()
	cli, _ := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)}) // ephemeral, like lwIP
	const id = 0x5a3c
	cli.WriteToUDP(lwipQuery(id, host), srv.LocalAddr().(*net.UDPAddr))
	buf := make([]byte, 1500)
	n, _, err := cli.ReadFromUDP(buf)
	if err != nil {
		fmt.Println("no reply:", err)
		os.Exit(1)
	}
	r := buf[:n]
	fail := func(why string) { fmt.Println("lwIP would reject:", why); os.Exit(1) }
	// dns_recv(): txid, response flag, exactly one question
	if binary.BigEndian.Uint16(r[0:]) != id { fail("id") }
	if r[2]&0x80 == 0 { fail("not a response") }
	if binary.BigEndian.Uint16(r[4:]) != 1 { fail("question count") }
	// dns_compare_name() + question type/class
	name, off, err := readDNSName(r, 12)
	if err != nil || !strings.EqualFold(strings.TrimSuffix(name, "."), host) { fail("question name") }
	if binary.BigEndian.Uint16(r[off:]) != 1 || binary.BigEndian.Uint16(r[off+2:]) != 1 { fail("question type/class") }
	off += 4
	// answer: skip name, require class IN (0x0001 exactly), type A, length 4
	_, off, err = readDNSName(r, off)
	if err != nil { fail("answer name") }
	typ, cls := binary.BigEndian.Uint16(r[off:]), binary.BigEndian.Uint16(r[off+2:])
	ttl, rdlen := binary.BigEndian.Uint32(r[off+4:]), binary.BigEndian.Uint16(r[off+8:])
	if typ != 1 || cls != 1 || rdlen != 4 { fail(fmt.Sprintf("answer type=%d class=%#x len=%d", typ, cls, rdlen)) }
	fmt.Printf("OK: lwIP accepts the reply -> %s = %s (ttl %ds)\n", host, net.IP(r[off+10:off+14]), ttl)
}
