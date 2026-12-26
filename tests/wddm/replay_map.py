# SPDX-License-Identifier: GPL-2.0-or-later
"""Replay the pinned Neptune map/unmap functions with synthetic D3D11 memory."""
import sys
from pathlib import Path

sys.path.insert(0,str(Path(__file__).resolve().parents[2]/'scripts'))
from guard_neptune_maps import patch

c = patch(Path(sys.argv[1]).read_text(encoding="utf-8"))
print(r'''
#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
typedef int HRESULT;
typedef unsigned D3D11_MAP;
typedef size_t SIZE_T;
typedef struct { void *pData; unsigned RowPitch, DepthPitch; } D3D11_MAPPED_SUBRESOURCE;
typedef struct { size_t Begin,End; } D3D12_RANGE;
typedef int (*PFN_ID3D11DeviceContext_Map)(void*,void*,unsigned,unsigned,unsigned,D3D11_MAPPED_SUBRESOURCE*);
typedef void (*PFN_ID3D11DeviceContext_Unmap)(void*,void*,unsigned);
typedef void (*PFN_ID3D11DeviceContext_Flush)(void*);
typedef int (*PFN_ID3D12Resource_Map)(void*,unsigned,const D3D12_RANGE*,void**);
typedef void (*PFN_ID3D12Resource_Unmap)(void*,unsigned,const D3D12_RANGE*);
struct npt_sync_map_entry {
 uint64_t resource_id;
 uint32_t subresource,access_flags;
 void *mapped_data;
 unsigned mapped_size;
 bool persistent,external;
};
struct npt_context {
 struct { unsigned cap,count; struct npt_sync_map_entry *entries; } sync_maps;
};
struct npt_resource { size_t size; union {void *data;} u; };
struct npt_d3d_library { int (*pfn_d3d11_buffer_external_cookie)(void*,void*,unsigned*); };
#define npt_log(...) ((void)0)
#define npt_context_lookup_object(ctx,...) (ctx)
#define npt_resource_family_matches(...) 1
#define npt_access_flags_to_d3d11_map(f) (f)
#define npt_renderer_get_library() NULL
#define NPT_COM_VTBL_FUNC(t,v,name) ((t)(name))
#define NPT_VTBL_ID3D12Resource_Map NULL
#define NPT_VTBL_ID3D12Resource_Unmap NULL
#define NPT_VTBL_ID3D11DeviceContext_Map begin
#define NPT_VTBL_ID3D11DeviceContext_Unmap fake_unmap
#define NPT_VTBL_ID3D11DeviceContext_Flush NULL
#define NPT_E_FAIL -1
#define NPT_FAILED(hr) ((hr)<0)
#define NPT_E_INVALIDARG -2
#define NPT_E_OUTOFMEMORY -3
#define NPT_MAP_RANGE_NULL UINT64_MAX
#define NPT_EXTERNAL_COOKIE_NONE UINT32_MAX
#define NPT_S_OK 0
#define D3D11_MAP_FLAG_DO_NOT_WAIT 4
#define NPT_MAP_ACCESS_READ 1
#define NPT_MAP_ACCESS_WRITE 2
#define NPT_MAP_ACCESS_PERSISTENT 8
enum { N=0xb8080 };
static unsigned char buffer[N],slot[N+64];
static int inaccessible=1,releases;
static int begin(void* c,void *r,unsigned s,unsigned a,unsigned f,D3D11_MAPPED_SUBRESOURCE *out) {
 out->pData=inaccessible ? NULL : buffer;
 out->DepthPitch=out->RowPitch=N;
 return 0;
}
static void fake_unmap(void* c,void *r,unsigned s) { releases++; }
''')
print(c[c.index('static struct npt_sync_map_entry *'):c.index('/* MAP/UNMAP copy')])
print(r'''
int main(void){
 struct npt_context state={0};
 struct npt_resource shm={.size=sizeof slot,.u.data=slot};
 unsigned a,b,n,cookie;
 #define MAP(flags) npt_resource_map_pinned(&state,1,2,0,(flags),0,&shm,0,0,N,0,0,64,&a,&b,&n,&cookie)
 #define UNMAP(off,len,flags) npt_resource_unmap_pinned(&state,1,2,0,&shm,(off),(len),(flags),0,0)
 assert(MAP(2)<0 && releases==1 && !state.sync_maps.count);
 assert(MAP(1)<0 && releases==2 && !state.sync_maps.count);
 assert(UNMAP(64,N,2)<0 && releases==3);
 inaccessible=0;
 memset(slot,0x4c,sizeof slot);
 assert(!MAP(2) && n==N && state.sync_maps.count==1);
 assert(!UNMAP(64,N,0) && releases==4 && !state.sync_maps.count);
 assert(!memcmp(buffer,slot+64,N));
 assert(!MAP(2)); state.sync_maps.entries[0].mapped_data=NULL;
 assert(UNMAP(64,N,0)<0 && releases==5 && !state.sync_maps.count);
 assert(!MAP(2)); assert(UNMAP(65,0,0)<0 && releases==6 && !state.sync_maps.count);
 assert(UNMAP(65,UINT64_MAX,2)<0 && releases==6);
 assert(!UNMAP(64,N,2) && releases==7);
 assert(!MAP(1) && !UNMAP(64,0,0) && releases==8 && !state.sync_maps.count);
 free(state.sync_maps.entries);
 puts("Neptune D3D11 replay passed: 8 balanced unmaps, null, truncated, full write, read, rename.");
}
''')
