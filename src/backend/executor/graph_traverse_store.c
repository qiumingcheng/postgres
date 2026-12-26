/*-------------------------------------------------------------------------
 * graph_traverse_store.c
 *    Snapshot-local access to a property graph's ordinary element tables.
 *
 * The catalog supplies both identities and the orientation of the edge.
 * Reuse ordinary table slots and B-tree scans. Cache visible vertex IDs
 * only within a single search. Results are copied into the caller's context.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/relation.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/transam.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_index.h"
#include "catalog/pg_namespace_d.h"
#include "catalog/pg_opfamily_d.h"
#include "catalog/pg_propgraph_element.h"
#include "catalog/pg_propgraph_element_label.h"
#include "catalog/pg_propgraph_label_property.h"
#include "catalog/pg_propgraph_property.h"
#include "catalog/pg_statistic.h"
#include "common/hashfn.h"
#include "executor/graph_access.h"
#include "executor/graph_traverse.h"
#include "executor/graph_traverse_qual.h"
#include "executor/tuptable.h"
#include "miscadmin.h"
#include "nodes/miscnodes.h"
#include "port/pg_bitutils.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/catcache.h"
#include "utils/float.h"
#include "utils/fmgrprotos.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/numeric.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"

typedef struct TraverseProbe
{
	AttrNumber	attno;
	Oid			type;
	Relation	index;
	IndexScanDesc scan;
} TraverseProbe;

typedef struct VisibleVertex
{
	int64		id;
	bool		valid;
} VisibleVertex;

/*
 * A vertex has an identity probe. An edge has endpoint probes and uses
 * the identity column only to read edge IDs from its visible tuples.
 * Connections are between graph elements, even for aliases of one table.
 */
typedef struct TraverseElement
{
	Oid			oid;
	NameData	alias;
	Relation	rel;
	TupleTableSlot *slot;
	TraverseProbe key;
	struct TraverseElement *source;
	struct TraverseElement *destination;
	TraverseProbe src;
	TraverseProbe dst;
	struct TraverseQual *quals;
} TraverseElement;

/*
 * The hash key is exactly the first two fields. The token is a dense,
 * one-based array offset, never a hash value. Entries in a dynahash table
 * have stable addresses. Vertex and edge OIDs share one catalog.
 */
typedef struct TraverseIdentity
{
	int64		key;
	Oid			oid;
	uint32		token;
	TraverseElement *element;
	bool		visible;
} TraverseIdentity;

struct GgcTraverseStore
{
	MemoryContext context;
	Snapshot	snapshot;
	Relation	graph;
	TraverseElement *vertices;
	TraverseElement *edges;
	int			nvertices;
	int			nedges;
	bool		out_indexed;
	bool		in_indexed;
	int			max_neighbors;
	MemoryContext qual_context;
	MemoryContext qual_scratch;
	AttrNumber	weight_attno;
	Oid			weight_type;
	bool		weight_validated;

	/* Single-element searches use original integer IDs directly. */
	HTAB	   *vertex_filter;
	HTAB	   *edge_filter;
	VisibleVertex *visible;
	uint32		nvisible;

	/* Pattern searches intern only anchors and encountered identities. */
	HTAB	   *identities;
	TraverseIdentity **tokens;
	uint32		ntokens;
	uint32		capacity;
	uint32		max_tokens;
};

/* Keys, endpoint mappings and equality operators are catalog arrays. */
static Datum
mapping_value(HeapTuple tuple, AttrNumber column, Oid type)
{
	bool		isnull;
	Datum		datum;
	Datum	   *values;
	ArrayType  *array;
	int			n;

	datum = SysCacheGetAttr(PROPGRAPHELOID, tuple, column, &isnull);
	if (isnull)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal requires a complete element mapping")));
	array = DatumGetArrayTypeP(datum);
	if (ARR_ELEMTYPE(array) != type || ARR_NDIM(array) != 1 ||
		ARR_DIMS(array)[0] != 1 || ARR_HASNULL(array))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal requires single-column keys and references")));
	deconstruct_array_builtin(array, type, &values, NULL, &n);
	Assert(n == 1);
	return values[0];
}

static Oid
key_type(Relation rel, AttrNumber attno, bool identity)
{
	TupleDesc	desc = RelationGetDescr(rel);
	Form_pg_attribute attr;

	if (attno <= 0 || attno > desc->natts)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_COLUMN_REFERENCE),
				 errmsg("invalid graph key column in relation \"%s\"",
						RelationGetRelationName(rel))));
	attr = TupleDescAttr(desc, attno - 1);
	if (attr->attisdropped || attr->attgenerated == ATTRIBUTE_GENERATED_VIRTUAL ||
		!GgcIntegerKeyType(attr->atttypid) ||
		(identity && TupleDescCompactAttr(desc, attno - 1)->attnullability != ATTNULLABLE_VALID))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal requires stored integer keys and non-null identities")));
	return attr->atttypid;
}

/* regclass values and catalog OIDs can bypass name resolution entirely. */
static void
check_access(Relation rel, ObjectType kind)
{
	Oid			nsp = RelationGetNamespace(rel);
	AclResult	result;

	result = object_aclcheck(NamespaceRelationId, nsp, GetUserId(), ACL_USAGE);
	if (result != ACLCHECK_OK)
		aclcheck_error(result, OBJECT_SCHEMA, get_namespace_name(nsp));
	result = pg_class_aclcheck(RelationGetRelid(rel), GetUserId(), ACL_SELECT);
	if (result != ACLCHECK_OK)
		aclcheck_error(result, kind, RelationGetRelationName(rel));
}

/*
 * Like GRAPH_TABLE, hold the graph and element locks through transaction
 * end. The direct scans below cannot execute row policies or expand children.
 */
static Relation
open_element(Oid relid)
{
	Relation	rel = table_open(relid, AccessShareLock);

	check_access(rel, OBJECT_TABLE);
	if (rel->rd_rel->relrowsecurity)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal does not support row-level security on relation \"%s\"",
						RelationGetRelationName(rel))));
	if (rel->rd_rel->relkind != RELKIND_RELATION ||
		rel->rd_rel->relam != HEAP_TABLE_AM_OID ||
		rel->rd_rel->relhassubclass || RELATION_IS_OTHER_TEMP(rel))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal requires ordinary heap tables without inheritance")));
	return rel;
}

/*
 * Vertex and edge identities need a proof of uniqueness. For an endpoint
 * probe just the leading key is needed, and a missing index is harmless.
 * Observe the same HOT safety horizon as get_relation_info(). Inspect
 * null flags only, without constant-folding user-defined expressions.
 */
static Relation
find_index(Relation rel, AttrNumber attno, Oid type, bool identity)
{
	List	   *indexes = RelationGetIndexList(rel);
	Relation	result = NULL;

	foreach_oid(oid, indexes)
	{
		Relation	idx = index_open(oid, AccessShareLock);
		Form_pg_index ind = idx->rd_index;

		if (idx->rd_rel->relam == BTREE_AM_OID &&
			ind->indrelid == RelationGetRelid(rel) &&
			ind->indisvalid && ind->indisready && ind->indislive &&
			(!ind->indcheckxmin ||
			 TransactionIdPrecedes(HeapTupleHeaderGetXmin(idx->rd_indextuple->t_data),
								   TransactionXmin)) &&
			ind->indnkeyatts >= 1 && ind->indkey.values[0] == attno &&
			idx->rd_opfamily[0] == INTEGER_BTREE_FAM_OID &&
			idx->rd_opcintype[0] == type &&
			(!identity || (ind->indisunique && ind->indimmediate &&
						   ind->indnkeyatts == 1)) &&
			heap_attisnull(idx->rd_indextuple, Anum_pg_index_indpred, NULL) &&
			heap_attisnull(idx->rd_indextuple, Anum_pg_index_indexprs, NULL))
		{
			result = idx;
			break;
		}
		index_close(idx, AccessShareLock);
	}
	list_free(indexes);
	if (!result && identity)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal requires an immediate unique B-tree on the identity of relation \"%s\"",
						RelationGetRelationName(rel))));
	return result;
}

static void
open_probe(TraverseProbe *probe, Relation rel, Snapshot snapshot, bool identity)
{
	probe->type = key_type(rel, probe->attno, identity);
	probe->index = find_index(rel, probe->attno, probe->type, identity);
	if (probe->index)
		probe->scan = index_beginscan(rel, probe->index, snapshot, NULL, 1, 0, 0);
}

static void
close_probe(TraverseProbe *probe)
{
	if (probe->index)
	{
		index_endscan(probe->scan);
		index_close(probe->index, NoLock);
	}
}

static void
check_direction(GgcSearchDir direction)
{
	if (direction != GGC_DIR_OUT && direction != GGC_DIR_IN &&
		direction != GGC_DIR_BOTH)
		elog(ERROR, "invalid graph traversal direction");
}

/* Open each distinct vertex element only once, including shared endpoints. */
static TraverseElement *
open_vertex(GgcTraverseStore *store, Oid oid)
{
	TraverseElement *vertex;
	HeapTuple	tuple;
	Form_pg_propgraph_element v;

	for (int i = 0; i < store->nvertices; i++)
		if (store->vertices[i].oid == oid)
			return &store->vertices[i];

	tuple = SearchSysCache1(PROPGRAPHELOID, ObjectIdGetDatum(oid));
	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "cache lookup failed for graph vertex %u", oid);
	v = (Form_pg_propgraph_element) GETSTRUCT(tuple);
	if (v->pgepgid != RelationGetRelid(store->graph) || v->pgekind != PGEKIND_VERTEX)
		elog(ERROR, "invalid property graph vertex mapping");

	vertex = &store->vertices[store->nvertices++];
	vertex->oid = oid;
	vertex->alias = v->pgealias;
	vertex->rel = open_element(v->pgerelid);
	vertex->key.attno = DatumGetInt16(mapping_value(tuple, Anum_pg_propgraph_element_pgekey, INT2OID));
	ReleaseSysCache(tuple);
	open_probe(&vertex->key, vertex->rel, store->snapshot, true);
	vertex->slot = table_slot_create(vertex->rel, NULL);
	return vertex;
}

static void
open_edge(GgcTraverseStore *store, const char *edge_alias, bool pattern)
{
	Oid			graph = RelationGetRelid(store->graph);
	NameData	alias;
	HeapTuple	tuple;
	Form_pg_propgraph_element e;
	TraverseElement *edge;
	Relation	edge_index;
	Oid			src_eq;
	Oid			dst_eq;

	/* A literal, case-sensitive alias within this graph, never SQL text. */
	if (!edge_alias || !edge_alias[0] || strlen(edge_alias) >= NAMEDATALEN)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_NAME),
				 errmsg("invalid property graph edge alias")));
	namestrcpy(&alias, edge_alias);
	tuple = SearchSysCache2(PROPGRAPHELALIAS, ObjectIdGetDatum(graph), NameGetDatum(&alias));
	if (!HeapTupleIsValid(tuple))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("edge alias \"%s\" does not exist in property graph \"%s\"",
						edge_alias, RelationGetRelationName(store->graph))));
	e = (Form_pg_propgraph_element) GETSTRUCT(tuple);
	if (e->pgepgid != graph || e->pgekind != PGEKIND_EDGE ||
		!OidIsValid(e->pgesrcvertexid) || !OidIsValid(e->pgedestvertexid))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal requires an edge element")));
	if (!pattern && e->pgesrcvertexid != e->pgedestvertexid)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal requires an edge between instances of the same vertex element")));
	for (int i = 0; i < store->nedges; i++)
		if (store->edges[i].oid == e->oid)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("duplicate property graph edge alias \"%s\"", edge_alias)));

	edge = &store->edges[store->nedges++];
	edge->oid = e->oid;
	edge->alias = e->pgealias;
	edge->source = open_vertex(store, e->pgesrcvertexid);
	edge->destination = open_vertex(store, e->pgedestvertexid);
	edge->rel = open_element(e->pgerelid);
	edge->key.attno = DatumGetInt16(mapping_value(tuple, Anum_pg_propgraph_element_pgekey, INT2OID));
	edge->src.attno = DatumGetInt16(mapping_value(tuple, Anum_pg_propgraph_element_pgesrckey, INT2OID));
	edge->dst.attno = DatumGetInt16(mapping_value(tuple, Anum_pg_propgraph_element_pgedestkey, INT2OID));
	if (DatumGetInt16(mapping_value(tuple, Anum_pg_propgraph_element_pgesrcref, INT2OID)) != edge->source->key.attno ||
		DatumGetInt16(mapping_value(tuple, Anum_pg_propgraph_element_pgedestref, INT2OID)) != edge->destination->key.attno)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("both graph endpoints must reference the vertex identity")));
	src_eq = DatumGetObjectId(mapping_value(tuple, Anum_pg_propgraph_element_pgesrceqop, OIDOID));
	dst_eq = DatumGetObjectId(mapping_value(tuple, Anum_pg_propgraph_element_pgedesteqop, OIDOID));
	ReleaseSysCache(tuple);

	edge->key.type = key_type(edge->rel, edge->key.attno, true);
	edge_index = find_index(edge->rel, edge->key.attno, edge->key.type, true);
	index_close(edge_index, NoLock);
	open_probe(&edge->src, edge->rel, store->snapshot, false);
	open_probe(&edge->dst, edge->rel, store->snapshot, false);
	/* PGQ comparisons put the referenced vertex on the left. */
	if (src_eq != get_opfamily_member(INTEGER_BTREE_FAM_OID, edge->source->key.type,
									   edge->src.type, BTEqualStrategyNumber) ||
		dst_eq != get_opfamily_member(INTEGER_BTREE_FAM_OID, edge->destination->key.type,
									   edge->dst.type, BTEqualStrategyNumber))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal requires built-in integer endpoint equality")));

	edge->slot = table_slot_create(edge->rel, NULL);
	store->out_indexed &= edge->src.index != NULL;
	store->in_indexed &= edge->dst.index != NULL;
}

static GgcTraverseStore *
open_store(Oid graph, const char **edges, int nedges, GgcSearchDir direction,
		   Size budget, bool pattern)
{
	MemoryContext context;
	MemoryContext old;
	GgcTraverseStore *store;

	check_direction(direction);
	if (!edges || nedges <= 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("graph traversal requires at least one edge alias")));
	if (!ActiveSnapshotSet() || !IsMVCCSnapshot(GetActiveSnapshot()))
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("graph traversal requires an active MVCC snapshot")));

	budget = Min(budget, MaxAllocSize);
	if ((Size) nedges > MaxAllocSize / (2 * sizeof(TraverseElement)))
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("too many graph edge aliases")));
	context = AllocSetContextCreate(CurrentMemoryContext, "Graph traversal scans",
									ALLOCSET_SMALL_SIZES);
	old = MemoryContextSwitchTo(context);
	store = palloc0_object(GgcTraverseStore);
	store->context = context;
	store->max_neighbors = budget / sizeof(GgcNeighbor);
	store->snapshot = RegisterSnapshot(GetActiveSnapshot());
	store->graph = relation_open(graph, AccessShareLock);
	if (store->graph->rd_rel->relkind != RELKIND_PROPGRAPH)
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("\"%s\" is not a property graph", RelationGetRelationName(store->graph))));
	check_access(store->graph, OBJECT_PROPGRAPH);

	store->out_indexed = store->in_indexed = true;
	store->vertices = palloc0_array(TraverseElement, pattern ? 2 * nedges : 1);
	store->edges = palloc0_array(TraverseElement, nedges);
	for (int i = 0; i < nedges; i++)
	{
		CHECK_FOR_INTERRUPTS();
		open_edge(store, edges[i], pattern);
	}
	if (pattern)
	{
		HASHCTL		ctl = {0};

		ctl.keysize = offsetof(TraverseIdentity, token);
		ctl.entrysize = sizeof(TraverseIdentity);
		ctl.hcxt = context;
		store->identities = hash_create("Graph traversal identities", 32, &ctl,
										HASH_CONTEXT | HASH_BLOBS | HASH_ELEM);
		/* Include hash links, buckets and up to two reverse slots per ID. */
		store->max_tokens = budget / (sizeof(TraverseIdentity) + 48);
	}
	else
	{
		/* A direct-mapped cache needs no per-probe allocation or eviction
		 * list. Use at most 1/64 of the budget, capped at 8192 entries. */
		store->nvisible = Min(budget / 64 / sizeof(VisibleVertex), 8192);
		if (store->nvisible)
		{
			store->nvisible = pg_prevpower2_32(store->nvisible);
			store->visible = palloc0_array(VisibleVertex, store->nvisible);
		}
	}
	MemoryContextSwitchTo(old);
	return store;
}

GgcTraverseStore *
GgcTraverseOpen(Oid graph, const char *edge_alias, GgcSearchDir direction, Size budget)
{
	return open_store(graph, &edge_alias, 1, direction, budget, false);
}

GgcTraverseStore *
GgcTraverseOpenPattern(Oid graph, const char **edges, int nedges,
					   GgcSearchDir direction, Size budget)
{
	return open_store(graph, edges, nedges, direction, budget, true);
}

bool
GgcTraverseIndexed(GgcTraverseStore *store, GgcSearchDir direction)
{
	check_direction(direction);
	return (direction == GGC_DIR_IN || store->out_indexed) &&
		(direction == GGC_DIR_OUT || store->in_indexed);
}

/* Identities live in the store context, never in a caller's scratch space. */
static TraverseIdentity *
lookup_identity(GgcTraverseStore *store, TraverseElement *element, int64 key,
				bool create)
{
	TraverseIdentity lookup = {.key = key, .oid = element->oid};
	TraverseIdentity *entry;
	bool		found;

	entry = hash_search(store->identities, &lookup,
						create ? HASH_ENTER : HASH_FIND, &found);
	if (!create || found)
		return entry;
	if (store->ntokens >= store->max_tokens)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("graph element identities exceed the traversal memory budget"),
				 errhint("Increase work_mem or restrict the path search.")));
	if (store->ntokens == store->capacity)
	{
		uint32		capacity = store->capacity ? store->capacity * 2 : 32;

		store->capacity = Min(capacity, store->max_tokens);
		if (store->tokens)
			store->tokens = repalloc_array(store->tokens, TraverseIdentity *, store->capacity);
		else
			store->tokens = MemoryContextAlloc(store->context,
											  sizeof(TraverseIdentity *) * store->capacity);
	}
	store->tokens[store->ntokens++] = entry;
	entry->token = store->ntokens;
	entry->element = element;
	entry->visible = false;
	return entry;
}

static TraverseIdentity *
get_identity(GgcTraverseStore *store, int64 token, bool edge)
{
	TraverseIdentity *entry;

	if (token <= 0 || token > store->ntokens)
		elog(ERROR, "invalid graph element token");
	entry = store->tokens[token - 1];
	if ((entry->element->source != NULL) != edge)
		elog(ERROR, "unexpected graph element kind");
	return entry;
}

int64
GgcTraverseBindVertex(GgcTraverseStore *store, const char *alias, int64 key)
{
	if (!alias || !alias[0] || strlen(alias) >= NAMEDATALEN)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_NAME),
				 errmsg("invalid property graph vertex alias")));
	for (int i = 0; i < store->nvertices; i++)
	{
		TraverseElement *vertex = &store->vertices[i];

		if (strcmp(alias, NameStr(vertex->alias)) == 0)
			return store->identities ? lookup_identity(store, vertex, key, true)->token : key;
	}
	ereport(ERROR,
			(errcode(ERRCODE_UNDEFINED_OBJECT),
			 errmsg("vertex alias \"%s\" is not an endpoint of the selected graph edges", alias)));
	pg_unreachable();
}

int64
GgcTraverseDecode(GgcTraverseStore *store, bool edge, int64 token, const char **alias)
{
	TraverseElement *element;

	if (store->identities)
	{
		TraverseIdentity *entry = get_identity(store, token, edge);

		element = entry->element;
		token = entry->key;
	}
	else
		element = edge ? store->edges : store->vertices;
	if (alias)
		*alias = NameStr(element->alias);
	return token;
}

/* Caller-owned allowlists apply before traversal, including depth zero. */
void
GgcTraverseSetFilters(GgcTraverseStore *store, HTAB *vertices, HTAB *edges)
{
	if (store->identities && (vertices || edges))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal across element types does not support integer allowlists")));
	store->vertex_filter = vertices;
	store->edge_filter = edges;
	store->weight_validated = false;
	if (store->visible)
		MemSet(store->visible, 0, store->nvisible * sizeof(VisibleVertex));
}

#include "graph_traverse_qual.inc"

static void
start_probe(TraverseProbe *probe, int64 id)
{
	ScanKeyData key;

	GgcIntegerScanKey(&key, probe->type, BTEqualStrategyNumber, Int64GetDatum(id));
	index_rescan(probe->scan, &key, 1, NULL, 0);
}

static bool
probe_vertex(GgcTraverseStore *store, TraverseElement *vertex, int64 key)
{
	TraverseProbe *probe = &vertex->key;
	MemoryContext old;
	bool		found;

	old = MemoryContextSwitchTo(store->context);
	start_probe(probe, key);
	found = index_getnext_slot(probe->scan, ForwardScanDirection, vertex->slot);
	if (found && probe->scan->xs_recheck)
		elog(ERROR, "lossy graph vertex identity probe");
	if (found && vertex->quals)
		found = element_matches(store, vertex);
	ExecClearTuple(vertex->slot);
	/* Release pins before the caller does any further work. */
	index_rescan(probe->scan, NULL, 1, NULL, 0);
	MemoryContextSwitchTo(old);
	return found;
}

bool
GgcTraverseVertexExists(GgcTraverseStore *store, int64 id)
{
	VisibleVertex *entry = NULL;
	bool		found;

	CHECK_FOR_INTERRUPTS();
	if (store->identities)
	{
		TraverseIdentity *identity = get_identity(store, id, false);

		if (!identity->visible)
			identity->visible = probe_vertex(store, identity->element, identity->key);
		return identity->visible;
	}
	if (store->visible)
	{
		entry = &store->visible[murmurhash64(id) & (store->nvisible - 1)];
		if (entry->valid && entry->id == id)
			return true;
	}
	if (store->vertex_filter &&
		!hash_search(store->vertex_filter, &id, HASH_FIND, NULL))
		return false;
	found = probe_vertex(store, store->vertices, id);
	if (found && entry)
		*entry = (VisibleVertex) {id, true};
	return found;
}

/* Never populate the pattern map with invisible or dangling references. */
static bool
pattern_neighbor(GgcTraverseStore *store, TraverseElement *vertex, int64 *id)
{
	TraverseIdentity *identity = lookup_identity(store, vertex, *id, false);

	if (!identity || !identity->visible)
	{
		if (!probe_vertex(store, vertex, *id))
			return false;
		if (!identity)
			identity = lookup_identity(store, vertex, *id, true);
		identity->visible = true;
	}
	*id = identity->token;
	return true;
}

/*
 * Each applicable edge element has one or two possible orientations. Use
 * two index probes for BOTH, or a single heap pass if either is unavailable.
 * A self-loop can arise only when the endpoint elements are identical.
 */
typedef struct NeighborList
{
	MemoryContext caller;
	GgcNeighbor *items;
	double	  **weights;
	int			max_neighbors;
	int			count;
	int			capacity;
	int			limit;
	int			sample_left;	/* zero for all actual traversals */
} NeighborList;

static bool
scan_neighbors(GgcTraverseStore *store, TraverseElement *edge, int64 id,
			   GgcSearchDir direction, NeighborList *list)
{
	TupleTableSlot *slot = edge->slot;
	bool		indexed = (direction == GGC_DIR_IN || edge->src.index) &&
		(direction == GGC_DIR_OUT || edge->dst.index);
	int			passes = (indexed && direction == GGC_DIR_BOTH) ? 2 : 1;

	for (int pass = 0; pass < passes; pass++)
	{
		bool		incoming = direction == GGC_DIR_IN || pass == 1;
		TraverseProbe *probe = incoming ? &edge->dst : &edge->src;
		TableScanDesc heap = NULL;
		bool		complete = true;

		if (indexed)
			start_probe(probe, id);
		else
			heap = table_beginscan(edge->rel, store->snapshot, 0, NULL, 0);
		while (indexed ? index_getnext_slot(probe->scan, ForwardScanDirection, slot) :
			   table_scan_getnextslot(heap, ForwardScanDirection, slot))
		{
			bool		isnull;
			Datum		value;
			int64		src;
			int64		dst;
			int64		neighbor;
			int64		edge_id;
			TraverseElement *vertex;

			CHECK_FOR_INTERRUPTS();
			/* Stop speculative work even when most edges fail their quals.
			 * Actual searches never inherit this sampling limit. */
			if (list->sample_left && --list->sample_left == 0)
			{
				complete = false;
				break;
			}
			value = slot_getattr(slot, edge->src.attno, &isnull);
			if (isnull)
				continue;
			src = GgcIntegerKeyValue(value, edge->src.type);
			value = slot_getattr(slot, edge->dst.attno, &isnull);
			if (isnull)
				continue;
			dst = GgcIntegerKeyValue(value, edge->dst.type);
			if (!incoming && src == id)
			{
				neighbor = dst;
				vertex = edge->destination;
			}
			else if (direction != GGC_DIR_OUT && dst == id &&
					 (pass == 0 || src != id))
			{
				neighbor = src;
				vertex = edge->source;
			}
			else
				continue;
			if (edge->quals && !element_matches(store, edge))
				continue;
			value = slot_getattr(slot, edge->key.attno, &isnull);
			if (isnull)
				elog(ERROR, "null graph edge identity");
			edge_id = GgcIntegerKeyValue(value, edge->key.type);
			if (store->identities)
			{
				if (!pattern_neighbor(store, vertex, &neighbor))
					continue;
			}
			else
			{
				if (store->edge_filter &&
					!hash_search(store->edge_filter, &edge_id, HASH_FIND, NULL))
					continue;
				if (neighbor != id && !GgcTraverseVertexExists(store, neighbor))
					continue;
			}
			if (list->count == list->limit)
			{
				complete = false;
				break;
			}
			if (list->count == list->capacity)
			{
				int			size = list->count ? list->count * 2 : 16;

				if (list->count >= list->max_neighbors)
					ereport(ERROR,
							(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
							 errmsg("graph adjacency exceeds the traversal memory budget")));
				list->capacity = Min(list->max_neighbors, size);
				if (list->items)
					list->items = repalloc_array(list->items, GgcNeighbor, list->capacity);
				else
					list->items = MemoryContextAlloc(list->caller, sizeof(GgcNeighbor) * list->capacity);
				if (list->weights)
				{
					if (*list->weights)
						*list->weights = repalloc_array(*list->weights, double, list->capacity);
					else
						*list->weights = MemoryContextAlloc(list->caller, sizeof(double) * list->capacity);
				}
			}
			if (list->weights)
				(*list->weights)[list->count] = edge_weight(store, slot);
			if (store->identities)
				edge_id = lookup_identity(store, edge, edge_id, true)->token;
			list->items[list->count++] = (GgcNeighbor) {neighbor, edge_id};
		}
		ExecClearTuple(slot);
		if (indexed)
			index_rescan(probe->scan, NULL, 1, NULL, 0);
		else
			table_endscan(heap);
		if (!complete)
			return false;
	}
	return true;
}

/* Probe only one indexed, single-edge adjacency. A full sample gives a
 * lower bound on the degree. Its row count never enters the result set. */
double
GgcTraverseSampleFanout(GgcTraverseStore *store, int64 id,
						GgcSearchDir direction, double estimate)
{
	NeighborList list = {.limit = 64, .max_neighbors = store->max_neighbors,
		.sample_left = 129};
	bool		complete;

	Assert(!store->identities && GgcTraverseIndexed(store, direction));
	list.caller = MemoryContextSwitchTo(store->context);
	complete = scan_neighbors(store, store->edges, id, direction, &list);
	MemoryContextSwitchTo(list.caller);
	if (list.items)
		pfree(list.items);
	if (complete)
		return list.count;
	return Max(estimate, list.count + (list.sample_left != 0));
}

int
GgcTraverseNeighbors(GgcTraverseStore *store, int64 id, GgcSearchDir direction,
					 GgcNeighbor **result)
{
	return GgcTraverseLimitedNeighbors(store, id, direction, result, -1);
}

/* An optional reverse probe may abandon a high-degree vertex. Return -1
 * after releasing the cursor and never offer partial results as a list. */
static int
expand_neighbors(GgcTraverseStore *store, int64 id, GgcSearchDir direction,
				 GgcNeighbor **result, int first, int end, int limit, double **weights)
{
	NeighborList list = {.limit = limit, .weights = weights,
		.max_neighbors = store->max_neighbors};
	bool		complete;

	check_direction(direction);
	*result = NULL;
	if (weights)
	{
		*weights = NULL;
		list.max_neighbors = (Size) store->max_neighbors * sizeof(GgcNeighbor) /
			(sizeof(GgcNeighbor) + sizeof(double));
	}
	if (!GgcTraverseVertexExists(store, id))
		return 0;
	list.caller = MemoryContextSwitchTo(store->context);
	if (!store->identities)
		complete = scan_neighbors(store, store->edges, id, direction, &list);
	else
	{
		TraverseIdentity *from = get_identity(store, id, false);

		complete = true;
		for (int i = first; i < end; i++)
		{
			TraverseElement *edge = &store->edges[i];
			bool		out = direction != GGC_DIR_IN && from->element == edge->source;
			bool		in = direction != GGC_DIR_OUT && from->element == edge->destination;
			GgcSearchDir local;

			if (!out && !in)
				continue;
			local = out && in ? GGC_DIR_BOTH : out ? GGC_DIR_OUT : GGC_DIR_IN;
			if (!scan_neighbors(store, edge, from->key, local, &list))
			{
				complete = false;
				break;
			}
		}
	}
	MemoryContextSwitchTo(list.caller);
	if (!complete)
	{
		if (list.items)
			pfree(list.items);
		if (weights && *weights)
		{
			pfree(*weights);
			*weights = NULL;
		}
		return -1;
	}
	*result = list.items;
	return list.count;
}

int
GgcTraverseLimitedNeighbors(GgcTraverseStore *store, int64 id,
							GgcSearchDir direction, GgcNeighbor **result, int limit)
{
	return expand_neighbors(store, id, direction, result, 0, store->nedges, limit, NULL);
}

int
GgcTraverseStepNeighbors(GgcTraverseStore *store, int64 id,
						 GgcSearchDir direction, GgcNeighbor **result, int step, int limit)
{
	if (step < 0 || step >= store->nedges)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("graph step refers to an unselected edge element")));
	return expand_neighbors(store, id, direction, result, step, step + 1, limit, NULL);
}

int
GgcTraverseWeightedNeighbors(GgcTraverseStore *store, int64 id,
							 GgcSearchDir direction, GgcNeighbor **result,
							 double **weights, int limit)
{
	if (!weights || !store->weight_attno)
		elog(ERROR, "graph traversal weight is not bound");
	if (!store->weight_validated)
		validate_weights(store);
	return expand_neighbors(store, id, direction, result, 0, store->nedges, limit, weights);
}

void
GgcTraverseClose(GgcTraverseStore *store)
{
	for (int i = 0; i < store->nedges; i++)
	{
		TraverseElement *edge = &store->edges[i];

		ExecDropSingleTupleTableSlot(edge->slot);
		close_probe(&edge->src);
		close_probe(&edge->dst);
		table_close(edge->rel, NoLock);
	}
	for (int i = 0; i < store->nvertices; i++)
	{
		TraverseElement *vertex = &store->vertices[i];

		ExecDropSingleTupleTableSlot(vertex->slot);
		close_probe(&vertex->key);
		table_close(vertex->rel, NoLock);
	}
	relation_close(store->graph, NoLock);
	UnregisterSnapshot(store->snapshot);
	MemoryContextDelete(store->context);
}
