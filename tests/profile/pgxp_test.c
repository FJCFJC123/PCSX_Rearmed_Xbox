/* Exercise the production producer, cache and address-keyed shadows. */
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
static int refuse;
static void *test_alloc(size_t n) { return refuse ? NULL : malloc(n); }
#define malloc test_alloc
#include "../../xbox/xbox_pgxp.c"
#undef malloc

int main(void)
{
    unsigned i, collisions=0, key, old;
    static unsigned keys[131072], used[131072];
    float x,y,w;
    const pgxp_screen *hit[3];
    pgxp_set_mode(PGXP_GEOMETRY);
    assert(xbox_pgxp_bytes()==1572864 && s_vc_bits==17);
    assert(!pgxp_get_vertex(0,&x,&y,&w));
    pgxp_gte_rtps(0.25f,-0.25f,12.0f,0,14);
    assert(pgxp_get_vertex(0xf800f800u,&x,&y,&w) && x==0.25f && y==-0.25f && w==1);
    /* All 2^22 normalized coordinates. Verify that aliases differing
     * only in unused bits hit and overwritten keys always miss. */
    for (i=0; i<4194304; ++i) {
        unsigned index;
        float px,py;
        key=(i&2047)|((i>>11)<<16);
        assert(norm_sxy(key)==(((unsigned)sext11(key)&65535u) |
                              ((unsigned)sext11(key>>16)<<16)));
        index=vc_index(norm_sxy(key));
        assert(index==((norm_sxy(key)*2654435761u)>>15));
        old=keys[index];
        px=(float)sext11(key)+0.125f;
        py=(float)sext11(key>>16)-0.375f;
        pgxp_gte_rtps(px,py,552.0f,key,12);
        assert(pgxp_get_vertex(key^0x9800e800u,&x,&y,&w));
        assert(x==px && y==py && w==1);
        pgxp_lookup_triangle(old,key^0x9800e800u,key,hit);
        assert(hit[0]==pgxp_lookup_screen(old));
        assert(hit[1]==hit[2] && hit[1]==pgxp_lookup_screen(key));
        if (used[index]) {
            assert(!pgxp_get_vertex(old,&x,&y,&w));
            ++collisions;
        }
        used[index]=1; keys[index]=key;
    }
    assert(collisions>=4194304-131072);
    /* Check signed wrap, both sides of the tolerance boundary, and
     * invalidation when an offscreen projection replaces a valid one. */
    for (i=0;i<32769;++i) {
        float p=((int)i-16384)*0.25f;
        float want=(float)sext11((unsigned)(int)p)+(p-(float)(int)p);
        assert(truncate_pos(p)==want);
    }
    pgxp_gte_rtps(-2047.75f,2047.75f,300,0,13);
    assert(pgxp_get_vertex(0,&x,&y,&w) && x==0.25f && y==-0.25f);
    pgxp_gte_rtps(2.0f,-2.0f,300,0,13);
    assert(pgxp_get_vertex(0,&x,&y,&w) && x==2.0f && y==-2.0f);
    pgxp_gte_rtps(2.001f,0.0f,300,0,13);
    assert(!pgxp_get_vertex(0,&x,&y,&w));
    pgxp_gte_rtps(0.0f,0.0f,300,0,13);
    pgxp_gte_rtps(0.0f,-2.001f,300,0,13);
    assert(!pgxp_get_vertex(0,&x,&y,&w));
    pgxp_gte_rtps(100.0f,100.0f,300,0,13);
    assert(!pgxp_get_vertex(0,&x,&y,&w));
    pgxp_set_mode(PGXP_GEOMETRY);
    assert(!pgxp_get_vertex(key,&x,&y,&w));
    for (i=PGXP_MEMORY; i<=PGXP_FULL; ++i) {
        pgxp_set_mode(i);
        assert(xbox_pgxp_bytes()==13u*1024*1024 && s_vc_bits==18);
        key=0x00020001;
        pgxp_gte_rtps(1.25f,2.5f,32767.5f,key,14);
        pgxp_mem_swc2(0x80200100,14,key);
        assert(pgxp_get_vertex_at(0x100,key,&x,&y,&w) && x==1.25f && y==2.5f && w==0.5f);
        assert(pgxp_get_vertex(key,&x,&y,&w) && w==1);
        pgxp_lookup_triangle(key,key+1,key|0xf800f800u,hit);
        assert(hit[0] && !hit[1] && hit[0]==hit[2]);
        pgxp_cpu_mfc2(5,14);
        pgxp_mem_sw(0x1f800000,5,key);
        assert(pgxp_get_vertex_at(0x1f800000,key,&x,&y,&w) && w==0.5f);
    }
    pgxp_set_mode(PGXP_OFF);
    assert(!xbox_pgxp_bytes() && !pgxp_get_vertex(key,&x,&y,&w));
    pgxp_lookup_triangle(0,1,key,hit);
    assert(!hit[0] && !hit[1] && !hit[2]);
    refuse=1;
    pgxp_set_mode(PGXP_GEOMETRY);
    assert(g_pgxp_mode==PGXP_OFF && !xbox_pgxp_bytes());
    printf("Geometry cache 1572864 bytes, all 4194304 coordinate pairs, %u replacements, depth and OOM passed\n",collisions);
    return 0;
}
