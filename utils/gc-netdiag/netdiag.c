/*
 * netdiag.c - stand-alone GameCube Ethernet test (libogc2). No game data needed.
 *
 * Boot netdiag.dol from Swiss. It reports the adapter, link and address, then
 * tests DNS, TCP, LAN discovery and UDP packet sizes against netdiag_peer.py.
 * The report is shown on screen and saved to netdiag.txt on the SD card.
 *
 * Optional netdiag.cfg in the SD card root:
 *   static 192.168.1.50 255.255.255.0 192.168.1.1
 *   peer 192.168.1.10
 *   master master.example.com 8080
 */
#include <gccore.h>
#include <network.h>
#include <fat.h>
#include <ogc/exi.h>
#include <ogc/lwp_watchdog.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "platform/gamecube/net_adapter.h"
#include "platform/gamecube/net_config.h"
#include "platform/gamecube/net_dns.h"

#define PEER_PORT 27900
#ifndef NETDIAG_PEER
#define NETDIAG_PEER ""	/* build-time default for "peer" */
#endif
#ifndef INADDR_NONE
#define INADDR_NONE 0xffffffffU
#endif

static char report[8192];
static size_t report_len;
static struct { char ip[16], mask[16], gw[16], peer[16], master[96]; int master_port, is_static; } cfg;
static u8 pkt[4200], rxbuf[4200];

static void say( const char *fmt, ... )
{
	char line[160];
	va_list ap;
	int n;

	va_start( ap, fmt );
	n = vsnprintf( line, sizeof( line ), fmt, ap );
	va_end( ap );
	if( n < 0 ) return;
	printf( "%s\n", line );
	SYS_Report( "netdiag: %s\n", line );
	if( report_len + strlen( line ) + 2 < sizeof( report ))
		report_len += sprintf( report + report_len, "%s\n", line );
}

static int ms_since( u64 start )
{
	return (int)diff_msec( start, gettime( ));
}

static void read_config( void )
{
	FILE *f = fopen( "netdiag.cfg", "r" );
	char line[160], host[96];
	int port;

	if( !f ) return;
	while( fgets( line, sizeof( line ), f ))
	{
		if( sscanf( line, "static %15s %15s %15s", cfg.ip, cfg.mask, cfg.gw ) == 3 )
			cfg.is_static = 1;
		else if( sscanf( line, "peer %15s", cfg.peer ) == 1 )
			;
		else if( sscanf( line, "master %95s %d", host, &port ) == 2 )
		{
			strcpy( cfg.master, host );
			cfg.master_port = port;
		}
	}
	fclose( f );
}

static void save_report( void )
{
	FILE *f = fopen( "netdiag.txt", "w" );

	if( !f )
	{
		say( "report: no SD card, photograph this screen" );
		return;
	}
	fwrite( report, 1, report_len, f );
	fclose( f );
	printf( "report: saved netdiag.txt\n" );
}

static int find_adapter( void )
{
	size_t i;
	int found = 0;

	for( i = 0; i < sizeof( gc_net_adapter_slots ) / sizeof( gc_net_adapter_slots[0] ); i++ )
	{
		u32 id = 0;

		if( !EXI_GetID( gc_net_adapter_slots[i].chan, gc_net_adapter_slots[i].dev, &id ))
			continue;
		if( !GC_NetAdapterName( id ))
			continue;
		say( "adapter: %s in %s", GC_NetAdapterName( id ), gc_net_adapter_slots[i].port );
		found = 1;
	}
	if( !found )
		say( "adapter: NONE FOUND in SP1, SP2 or the card slots" );
	return found;
}

static int bring_up( void )
{
	u64 start;
	s32 ret;
	u8 mac[6];

	if( cfg.is_static && !GC_NetValidateStatic( cfg.ip, cfg.mask, cfg.gw ))
	{
		say( "config: bad static address in netdiag.cfg" );
		return 0;
	}
	say( "link: connecting (%s), up to 30 s ...", cfg.is_static ? "static" : "dhcp" );
	start = gettime();
	ret = if_config( cfg.ip, cfg.mask, cfg.gw, !cfg.is_static );
	/* DHCP keeps running after a timeout; give a slow router a little longer. */
	while( ret < 0 && !cfg.is_static && ms_since( start ) < 30000 )
	{
		u32 ip = net_gethostip();

		if( ip )
		{
			struct in_addr a;

			a.s_addr = ip;
			strcpy( cfg.ip, inet_ntoa( a ));
			say( "link: DHCP answered late" );
			ret = 0;
			break;
		}
		VIDEO_WaitVSync();
	}
	if( ret < 0 || !net_gethostip( ))
	{
		say( "link: FAILED ret=%d after %d ms (cable? switch? DHCP?)", (int)ret, ms_since( start ));
		return 0;
	}
	say( "link: up in %d ms", ms_since( start ));
	say( "address: ip %s mask %s gw %s", cfg.ip, cfg.mask[0] ? cfg.mask : "?", cfg.gw[0] ? cfg.gw : "?" );
	if( net_get_mac_address( mac ) >= 0 )
		say( "mac: %02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5] );
	return 1;
}

static void set_addr( struct sockaddr_in *sa, u32 addr_be, int port )
{
	memset( sa, 0, sizeof( *sa ));
	sa->sin_len = sizeof( *sa );
	sa->sin_family = AF_INET;
	sa->sin_port = htons( port );
	sa->sin_addr.s_addr = addr_be;
}

static int wait_recv( int s, int ms, struct sockaddr_in *from )
{
	fd_set rd;
	struct timeval tv;
	socklen_t len = sizeof( *from );

	FD_ZERO( &rd );
	FD_SET( s, &rd );
	tv.tv_sec = ms / 1000;
	tv.tv_usec = ( ms % 1000 ) * 1000;
	if( net_select( s + 1, &rd, NULL, NULL, &tv ) <= 0 )
		return 0;
	return net_recvfrom( s, rxbuf, sizeof( rxbuf ), 0, (struct sockaddr *)from, &len );
}

static int udp_socket( void )
{
	int s = net_socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
	u32 on = 1;

	if( s >= 0 )
		net_setsockopt( s, SOL_SOCKET, SO_BROADCAST, &on, sizeof( on ));
	return s;
}

static u32 test_dns( const char *name )
{
	const char *servers[3];
	u32 result = 0;
	int i;

	servers[0] = cfg.gw;
	servers[1] = "1.1.1.1";
	servers[2] = "8.8.8.8";
	for( i = 0; i < 3; i++ )
	{
		struct sockaddr_in sa, from;
		size_t len;
		int s, n;
		u64 start;
		uint8_t ip[4];

		if( !servers[i][0] ) continue;
		len = GC_DnsBuildQuery( pkt, GC_DNS_MAX_PACKET, 0x4400 + i, name );
		s = udp_socket();
		if( s < 0 ) continue;
		set_addr( &sa, inet_addr( servers[i] ), 53 );
		start = gettime();
		net_sendto( s, pkt, len, 0, (struct sockaddr *)&sa, sizeof( sa ));
		n = wait_recv( s, 1500, &from );
		if( n > 0 && GC_DnsParseResponse( rxbuf, n, 0x4400 + i, ip ))
		{
			say( "dns: %s via %s ok %d ms (%u.%u.%u.%u)", name, servers[i], ms_since( start ), ip[0], ip[1], ip[2], ip[3] );
			if( !result ) memcpy( &result, ip, 4 );
		}
		else say( "dns: %s via %s FAILED", name, servers[i] );
		net_close( s );
	}
	return result;
}

static void test_tcp( const char *host, u32 addr_be, int port, const char *path )
{
	struct sockaddr_in sa;
	char req[256], status[64] = "";
	int s, n;
	u64 start = gettime();

	s = net_socket( AF_INET, SOCK_STREAM, IPPROTO_IP );
	if( s < 0 ) { say( "tcp: no socket (%d)", s ); return; }
	set_addr( &sa, addr_be, port );
	n = net_connect( s, (struct sockaddr *)&sa, sizeof( sa ));
	if( n < 0 )
		say( "tcp: connect %s:%d FAILED (%d)", host, port, n );
	else
	{
		snprintf( req, sizeof( req ), "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", path, host );
		net_send( s, req, strlen( req ), 0 );
		n = net_recv( s, status, sizeof( status ) - 1, 0 );
		status[n > 0 ? n : 0] = 0;
		status[strcspn( status, "\r\n" )] = 0;
		say( "tcp: %s:%d%s -> %s (%d ms)", host, port, path, status[0] ? status : "no reply", ms_since( start ));
	}
	net_close( s );
}

/* Same query the game's LAN tab sends. */
static void test_discovery( void )
{
	static const char query[] = "\xff\xff\xff\xffinfo 49";
	struct sockaddr_in sa, from;
	int s = udp_socket(), port, found = 0;
	u64 start;

	if( s < 0 ) return;
	for( port = 27015; port <= 27024; port++ )
	{
		set_addr( &sa, INADDR_BROADCAST, port );
		net_sendto( s, query, sizeof( query ) - 1, 0, (struct sockaddr *)&sa, sizeof( sa ));
	}
	start = gettime();
	while( ms_since( start ) < 2000 )
	{
		if( wait_recv( s, 250, &from ) <= 0 ) continue;
		say( "lan: game server at %s:%d", inet_ntoa( from.sin_addr ), ntohs( from.sin_port ));
		found++;
	}
	if( !found ) say( "lan: no game server answered (fine if none is running)" );
	net_close( s );
}

static void test_peer( void )
{
	/* Up to one Ethernet frame; the game splits anything bigger than 1400. */
	static const int sizes[] = { 64, 512, 1200, 1400, 1472 };
	struct sockaddr_in sa, from;
	int s = udp_socket(), i, k;
	u64 start;

	if( s < 0 ) return;
	set_addr( &sa, cfg.peer[0] ? inet_addr( cfg.peer ) : INADDR_BROADCAST, PEER_PORT );
	for( i = 0; i < 3; i++ )
	{
		net_sendto( s, "GCND?", 5, 0, (struct sockaddr *)&sa, sizeof( sa ));
		if( wait_recv( s, 700, &from ) >= 5 && !memcmp( rxbuf, "GCND!", 5 ))
			break;
	}
	if( i == 3 )
	{
		say( "peer: not found - run netdiag_peer.py on a PC on this network" );
		net_close( s );
		return;
	}
	say( "peer: %s", inet_ntoa( from.sin_addr ));
	set_addr( &sa, from.sin_addr.s_addr, PEER_PORT );
	for( i = 0; i < (int)( sizeof( sizes ) / sizeof( sizes[0] )); i++ )
	{
		int got = 0, total = 0, sent = 0;

		for( k = 0; k < 50; k++ )
		{
			int n;

			memset( pkt, k, sizes[i] );
			memcpy( pkt, "GCND", 4 );
			pkt[4] = i;
			pkt[5] = k;
			start = gettime();
			if( net_sendto( s, pkt, sizes[i], 0, (struct sockaddr *)&sa, sizeof( sa )) != sizes[i] )
				continue;
			sent++;
			while( ms_since( start ) < 250 )
			{
				n = wait_recv( s, 100, &from );
				if( n != sizes[i] || rxbuf[4] != i || rxbuf[5] != k ) continue;
				if( memcmp( rxbuf, pkt, sizes[i] )) continue;
				total += ticks_to_microsecs( gettime() - start );
				got++;
				break;
			}
		}
		say( "udp %4d bytes: %d/50 back (sent %d), avg %d us", sizes[i], got, sent, got ? total / got : 0 );
	}
	net_close( s );
}

static void run_tests( void )
{
	u32 ip;

	if( !find_adapter( )) return;
	if( !bring_up( )) return;
	ip = test_dns( "example.com" );
	if( cfg.master[0] )
	{
		u32 m = inet_addr( cfg.master );

		if( m == INADDR_NONE ) m = test_dns( cfg.master );
		if( m ) test_tcp( cfg.master, m, cfg.master_port, "/healthz" );
	}
	else if( ip ) test_tcp( "example.com", ip, 80, "/" );
	test_discovery();
	test_peer();
}

int main( void )
{
	GXRModeObj *mode;
	void *xfb;

	VIDEO_Init();
	PAD_Init();
	mode = VIDEO_GetPreferredMode( NULL );
	xfb = MEM_K0_TO_K1( SYS_AllocateFramebuffer( mode ));
	CON_Init( xfb, 16, 16, mode->fbWidth - 32, mode->xfbHeight - 32, mode->fbWidth * VI_DISPLAY_PIX_SZ );
	VIDEO_Configure( mode );
	VIDEO_SetNextFramebuffer( xfb );
	VIDEO_SetBlack( false );
	VIDEO_Flush();
	VIDEO_WaitVSync();
	VIDEO_WaitVSync();

	say( "netdiag %s", NETDIAG_VERSION );
	strcpy( cfg.peer, NETDIAG_PEER );
	if( fatInitDefault( )) read_config();
	run_tests();
	save_report();
	printf( "\nPress START to exit.\n" );
	for( ;; )
	{
		PAD_ScanPads();
		if( PAD_ButtonsDown( 0 ) & PAD_BUTTON_START ) break;
		VIDEO_WaitVSync();
	}
	return 0;
}
