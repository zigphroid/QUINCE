/* lib/qxipmap.c: where Quake's data sits in PSRAM, printed after a
 * timedemo in make xip-model's build only (-DQUINCE_XIPMAP; M5,
 * docs/XIPMODEL.md). tools/xipmodel.py reads these lines to name the
 * addresses tools/xipmodel.c's misses fall on. QUINCE's own.
 *
 * One line a region, "xipmap: NAME LO SIZE", LO in hex. The map's lumps
 * come from the world model's pointers and counts (gl_model.c's
 * Mod_LoadBrushModel), so each lump is named; the hunk's blocks and the
 * model cache's come from zone.c (qxipmap_hunk, QUINCE:), and the pool's
 * from qxipmap_malloc below, which lib/qproto.h puts in place of id's
 * mallocs, and which prints each as it goes. A later
 * line wins where two overlap, so the named lumps come after the hunk's
 * blocks that hold them. Printed after the window closes, so the prints
 * cost the timed frames nothing. */
#include "quakedef.h"
#include "qbench.h"

extern byte *lightmaps;         /* gl_rsurf.c */
extern int lightmap_bytes;
extern model_t *mod_known;      /* gl_model.c */
extern particle_t *particles;   /* r_part.c */
extern int r_numparticles;
extern unsigned char d_15to8table[65536];   /* lib/qvid.c */
void qxipmap_hunk(void);        /* zone.c */

/* The real malloc, compat's (COMPAT(3)), here only: lib/qproto.h made
 * malloc this function's name for every Quake file. */
#undef malloc
void *qxipmap_malloc(size_t n)
{
	void *p = malloc(n);
	printf("xipmap: malloc %08x %u\n", (unsigned)p, (unsigned)n);
	return p;
}

static void region(const char *name, const void *p, unsigned n)
{
	if (p && n)
		printf("xipmap: %s %08x %u\n", name, (unsigned)p, n);
}

void qxipmap_print(void)
{
	model_t *m = cl.worldmodel;
	qxipmap_hunk();
	if (m) {
		region("planes", m->planes, m->numplanes * sizeof(mplane_t));
		region("leafs", m->leafs, (m->numleafs + 1) * sizeof(mleaf_t));
		region("vertexes", m->vertexes, m->numvertexes * sizeof(mvertex_t));
		region("edges", m->edges, (m->numedges + 1) * sizeof(medge_t));
		region("nodes", m->nodes, m->numnodes * sizeof(mnode_t));
		region("texinfo", m->texinfo, m->numtexinfo * sizeof(mtexinfo_t));
		region("surfaces", m->surfaces, m->numsurfaces * sizeof(msurface_t));
		region("surfedges", m->surfedges, m->numsurfedges * sizeof(int));
		region("clipnodes", m->clipnodes, m->numclipnodes * sizeof(dclipnode_t));
		region("marksurfaces", m->marksurfaces, m->nummarksurfaces * sizeof(msurface_t *));
		region("submodels", m->submodels, m->numsubmodels * sizeof(dmodel_t));
	}
	region("mod_known", mod_known, 256 * sizeof(model_t));	/* gl_model.c's MAX_MOD_KNOWN */
	region("particles", particles, r_numparticles * sizeof(particle_t));
	/* gl_rsurf.c's MAX_LIGHTMAPS (20) blocks of 128 by 128 */
	region("lightmaps", lightmaps, 20 * 128 * 128 * lightmap_bytes);
	region("d_15to8table", d_15to8table, sizeof d_15to8table);
	region("cl_entities", cl_entities, sizeof cl_entities);
	region("cl_static_entities", cl_static_entities, sizeof cl_static_entities);
	region("cl_temp_entities", cl_temp_entities, sizeof cl_temp_entities);
	region("cl_efrags", cl_efrags, sizeof cl_efrags);
	region("sv", &sv, sizeof sv);
	printf("xipmap: end\n");
}
