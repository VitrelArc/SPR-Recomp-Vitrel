// The network of LAN Play (ov_lan.c): UDP in the player's own network, and the table another transport fills to take its
// place. Nothing in lan.c can reach past that network: a socket sends only
// to private addresses of the chosen adapter's subnet (or its broadcast), every packet leaves with a time to live of one,
// so that no router passes it on, and what comes from elsewhere is dropped. One implementation file, lan.c.
#pragma once
#include <stddef.h>
#include <stdint.h>

// Addresses and masks are in host byte order: 192.168.1.2 is 0xc0a80102.
enum { LAN_ROOM_NONE, LAN_ROOM_OPENED, LAN_ROOM_JOINED };
typedef struct {
    uint32_t addr, mask, gateway;   // gateway 0: none known
    char name[64];                  // the adapter, for the log
    int room;                       // LAN_ROOM_*: how an online transport got here
} LanNet;

// The rules, without any system call.
int lan_private(uint32_t addr);                          // 10/8, 172.16/12, 192.168/16 or 169.254/16
static inline uint32_t lan_broadcast(const LanNet *n) { return n->addr | ~n->mask; }
int lan_net_ok(const LanNet *n);                         // a private address, not the subnet's own or broadcast one
// The address a packet for to goes to: 255.255.255.255 becomes the subnet's broadcast; 0 when to may not be reached.
uint32_t lan_target(const LanNet *n, uint32_t to);
int lan_source_ok(const LanNet *n, uint32_t from);       // a packet from there is let in
int lan_parse(const char *s, uint32_t *addr);            // "192.168.1.2"; 1 on success
const char *lan_text(uint32_t addr, char buf[16]);

// Finds the network: the adapter that has the private address want (0: the one with the default route, else the first
// with a private address). 0 when there is none; why then says so.
int lan_find(LanNet *out, uint32_t want, char *why, size_t n);

// Sockets. Errors are negative Linux error numbers, which are the console's too.
enum { LAN_EAGAIN = 11, LAN_EACCES = 13, LAN_EINVAL = 22, LAN_EMFILE = 24, LAN_EMSGSIZE = 90, LAN_EPROTONOSUPPORT = 93,
       LAN_EADDRINUSE = 98, LAN_EADDRNOTAVAIL = 99, LAN_ENETDOWN = 100, LAN_ENETUNREACH = 101, LAN_ENOBUFS = 105 };
typedef intptr_t LanSock;                                // opaque; valid from open to close
int lan_open(const LanNet *net, LanSock *out);           // never blocks, may broadcast; 0 or an error
void lan_close(LanSock s);                               // no other call may use s any more
int lan_reuse(LanSock s);                                // several sockets may share a port
int lan_buffer(LanSock s, int receive, int bytes);       // at least bytes of buffer; never makes it smaller
int lan_bind(LanSock s, const LanNet *net, uint16_t *port);   // *port 0: any; the port it got comes back
int lan_send(LanSock s, const LanNet *net, const void *p, size_t len, uint32_t to, uint16_t port);   // bytes or an error
int lan_recv(LanSock s, const LanNet *net, void *p, size_t len, uint32_t *from, uint16_t *port);     // bytes or an error
int lan_wait(LanSock s, uint32_t ms);                    // 1 when something can be read or s was woken, 0 after ms
void lan_wake(LanSock s);                                // for good: every wait on s, present or later, returns at once

// A transport: the functions above behind a table, with the same meaning and the same errors. ov_lan.c calls nothing else.
//   open, close, wake and leave are called under ov_lan.c's lock: they must not block or call back into it.
//   send, recv, wait, wake, reuse, buffer and bind may run at the same time on one socket.
//   find may block. leave may come while it does, and each find that succeeded is followed by one leave before the next find.
//   leave may come while sockets are still open: they stay valid until close, but reach nobody.
//   is_up is called under ov_lan.c's lock too, between find and leave.
typedef struct {
    const char *name;                                    // the value of the setting net_transport
    // Called under ov_lan.c's lock when a find is about to come: a leave from then on ends that find. NULL: nothing to do
    void (*begin)(void);
    int (*find)(LanNet *out, uint32_t want, char *why, size_t n);
    void (*leave)(void);                                 // the network is no longer used; NULL: nothing to do
    int (*open)(const LanNet *net, LanSock *out);
    void (*close)(LanSock s);
    int (*reuse)(LanSock s);
    int (*buffer)(LanSock s, int receive, int bytes);
    int (*bind)(LanSock s, const LanNet *net, uint16_t *port);
    int (*send)(LanSock s, const LanNet *net, const void *p, size_t len, uint32_t to, uint16_t port);
    int (*recv)(LanSock s, const LanNet *net, void *p, size_t len, uint32_t *from, uint16_t *port);
    int (*wait)(LanSock s, uint32_t ms);
    void (*wake)(LanSock s);
    int (*is_up)(void);                                  // 0: the network is lost for good; NULL: it never is
} LanTransport;

const LanTransport *lan_transport(const char *name);     // NULL, "" or "lan": the UDP one above; NULL when unknown
void lan_choose(const char *name);                       // the transport of the button the player pressed; a string that stays
const char *lan_chosen(const char *otherwise);           // that name, or otherwise before the first one
// ov_lan.c, any thread: 1 while the game is in LAN Play. And the game went back to its online mode, which ends LAN Play and
// which it reports as an error of its own: tells the player what that means, unless something else ended it just before.
int lan_play_on(void);
void lan_play_left(void);
void lan_transport_add(const LanTransport *t);           // before main only, from a constructor in the transport's file
