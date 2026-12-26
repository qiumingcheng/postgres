/*-------------------------------------------------------------------------
 * graphidp.h
 *
 * Bounded search for connected, single-anchor graph expansion orders.
 * These estimates rank orders for subsequent physical path construction.
 *-------------------------------------------------------------------------
 */
#ifndef OPTIMIZER_GRAPHIDP_H
#define OPTIMIZER_GRAPHIDP_H

#define GGC_IDP_MAX_EDGES		64
#define GGC_IDP_MAX_VERTICES	(GGC_IDP_MAX_EDGES + 1)
#define GGC_IDP_MAX_PLANS		GGC_IDP_MAX_VERTICES
#define GGC_IDP_MAX_STATES		262144

typedef struct GgcIdpVertex
{
	int			id;				/* distinct variable ID, need not be dense */
	bool		can_start;
	double		rows;			/* filtered anchor cardinality */
	double		cost;			/* anchor scan cost */
} GgcIdpVertex;

typedef struct GgcIdpStep
{
	bool		enabled;		/* this physical direction is available */
	double		fanout;			/* before filters */
	double		selectivity;	/* edge filters only */
	double		vertex_selectivity; /* new target filters left after edge quals */
	double		lookup_cost;	/* per input binding */
	double		tuple_cost;		/* per edge visited */
	double		closure_selectivity; /* match an already-bound target */
} GgcIdpStep;

typedef struct GgcIdpEdge
{
	int			from;			/* vertex ID in the written order */
	int			to;				/* vertex ID in the written order */
	GgcIdpStep	forward;		/* from -> to */
	GgcIdpStep	reverse;		/* to -> from */
} GgcIdpEdge;

typedef struct GgcIdpRequest
{
	const GgcIdpVertex *vertices;
	const GgcIdpEdge *edges;
	int			nvertices;
	int			nedges;
	int			max_plans;		/* 1..GGC_IDP_MAX_PLANS */
	int			max_states;		/* transition attempts, 0 defaults to 32768 */
	int			max_depth;		/* edges per DP round, 0 defaults to 8 */
} GgcIdpRequest;

typedef struct GgcIdpPlan
{
	int			anchor;			/* vertex ID */
	double		rows;
	double		cost;
	int		   *order;			/* permutation of [0, nedges) */
	bool	   *reverse;		/* reverse[i] applies to edges[order[i]] */
} GgcIdpPlan;

typedef struct GgcIdpResult
{
	int			nplans;
	int			attempts;		/* costed transitions across all anchors */
	int			states;			/* retained states summed over DP levels */
	int			rounds;			/* maximum rounds at any one anchor */
	bool		complete;		/* no search truncation or prefix contraction */
	bool		limited;		/* budget, size limit or contraction reached */
	bool		shortlist_limited; /* max_plans omitted a feasible anchor */
	GgcIdpPlan *plans;			/* allocated in caller's current context */
} GgcIdpResult;

/*
 * Returns true iff at least one whole order was found.  Retain the cheapest
 * order for each reachable anchor first, then fill spare slots.  All costs
 * are estimates for ordering only.  Callers must still check path legality.
 * Selectivities must be in [0,1]. Use 1 for an absent filter.
 */
extern bool GgcGraphIdpSearch(const GgcIdpRequest *request, GgcIdpResult *result);

#endif							/* OPTIMIZER_GRAPHIDP_H */
