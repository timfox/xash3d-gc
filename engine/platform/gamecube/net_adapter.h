/* Ethernet adapter identification by EXI device ID. Pure C so it can be
 * unit-tested on the host; the IDs are the ones libogc2's drivers probe for. */
#ifndef GC_NET_ADAPTER_H
#define GC_NET_ADAPTER_H
#include <stdint.h>
#include <stddef.h>

/* EXI channel/device pairs an adapter can sit on. */
static const struct { int chan, dev; const char *port; } gc_net_adapter_slots[] =
{
	{ 0, 2, "SP1" },
	{ 2, 0, "SP2" },
	{ 0, 0, "SLOT A" },
	{ 1, 0, "SLOT B" },
};

static inline const char *GC_NetAdapterName( uint32_t id )
{
	switch( id )
	{
	case 0x04020200u: return "BROADBAND ADAPTER";
	case 0x03000000u: return "WIZNET W5500/W6100";
	case 0xFF800000u: return "WIZNET W6300";
	case 0xFA050000u: return "ENC28J60";
	default: return NULL;
	}
}
#endif
