/*-------------------------------------------------------------------------
 * graph_traverse_qual.inc
 *    Bind graph property predicates and weights once per invocation.
 *    Included by graph_traverse_store.c after the private store definition.
 *-------------------------------------------------------------------------
 */

typedef enum TraverseComparison
{
	TR_EQ, TR_NE, TR_LT, TR_LE, TR_GT, TR_GE, TR_IS_NULL, TR_NOT_NULL
} TraverseComparison;

typedef struct TraverseQual
{
	struct TraverseQual *next;
	AttrNumber	attno;
	Oid			type;
	Oid			collation;
	TraverseComparison op;
	Datum		value;
	int			integer_tie;
} TraverseQual;

/*
 * The store already checked schema USAGE, graph and table SELECT, and RLS.
 * Property visibility is an additional check. Never fall back to a column
 * name or evaluate a catalog expression. PGQ enforces a common expression
 * across labels exposing the same property on an element.
 */
static Form_pg_attribute
property_column(GgcTraverseStore *store, TraverseElement *element,
				const char *property)
{
	Oid			propid;
	CatCList   *labels;
	Node	   *expr = NULL;
	Var		   *var;
	TupleDesc	desc = RelationGetDescr(element->rel);
	Form_pg_attribute attr;

	if (!property || !*property || strlen(property) >= NAMEDATALEN)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invalid graph property name")));
	propid = GetSysCacheOid2(PROPGRAPHPROPNAME, Anum_pg_propgraph_property_oid,
							 ObjectIdGetDatum(RelationGetRelid(store->graph)),
							 CStringGetDatum(property));
	labels = SearchSysCacheList1(PROPGRAPHELEMENTLABELELEMENTLABEL,
								 ObjectIdGetDatum(element->oid));
	for (int i = 0; OidIsValid(propid) && i < labels->n_members; i++)
	{
		HeapTuple	label = &labels->members[i]->tuple;
		Oid			labelid = ((Form_pg_propgraph_element_label) GETSTRUCT(label))->oid;
		HeapTuple	tuple;

		CHECK_FOR_INTERRUPTS();
		tuple = SearchSysCache2(PROPGRAPHLABELPROP,
								ObjectIdGetDatum(labelid), ObjectIdGetDatum(propid));
		if (HeapTupleIsValid(tuple))
		{
			Datum		d = SysCacheGetAttrNotNull(PROPGRAPHLABELPROP, tuple,
												   Anum_pg_propgraph_label_property_plpexpr);

			expr = stringToNode(TextDatumGetCString(d));
			ReleaseSysCache(tuple);
			break;
		}
	}
	ReleaseSysCacheList(labels);
	if (!expr)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_COLUMN),
				 errmsg("property \"%s\" is not exposed by graph element \"%s\"",
						property, NameStr(element->alias))));
	if (!IsA(expr, Var))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal requires a direct column property")));
	var = castNode(Var, expr);
	if (var->varno != 1 || var->varlevelsup != 0 ||
		var->varattno <= 0 || var->varattno > desc->natts)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal requires an ordinary column property")));
	attr = TupleDescAttr(desc, var->varattno - 1);
	if (attr->attisdropped || attr->attgenerated == ATTRIBUTE_GENERATED_VIRTUAL ||
		attr->atttypid != var->vartype || attr->attcollation != var->varcollid)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph traversal requires a stored property with a matching type")));
	return attr;
}

static char *
qual_field(JsonbContainer *object, const char *name, bool optional)
{
	JsonbValue	value;

	if (!getKeyJsonValueFromContainer(object, name, strlen(name), &value))
	{
		if (optional)
			return NULL;
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("missing graph filter field \"%s\"", name)));
	}
	if (value.type != jbvString || value.val.string.len < 1 ||
		value.val.string.len >= NAMEDATALEN)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invalid graph filter field \"%s\"", name)));
	return pnstrdup(value.val.string.val, value.val.string.len);
}

static TraverseElement *
qual_element(GgcTraverseStore *store, const char *kind, const char *alias)
{
	TraverseElement *elements;
	int			count;

	if (pg_strcasecmp(kind, "vertex") == 0)
	{
		elements = store->vertices;
		count = store->nvertices;
	}
	else if (pg_strcasecmp(kind, "edge") == 0)
	{
		elements = store->edges;
		count = store->nedges;
	}
	else
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("expected \"vertex\" or \"edge\" in graph filter")));
	if (!alias)
	{
		if (count != 1)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("graph filter requires an unambiguous element alias")));
		return elements;
	}
	for (int i = 0; i < count; i++)
		if (strcmp(NameStr(elements[i].alias), alias) == 0)
			return &elements[i];
	ereport(ERROR,
			(errcode(ERRCODE_UNDEFINED_OBJECT),
			 errmsg("graph filter refers to an unselected element \"%s\"", alias)));
	pg_unreachable();
}

static TraverseComparison
qual_comparison(const char *op)
{
	if (strcmp(op, "=") == 0)
		return TR_EQ;
	if (strcmp(op, "<>") == 0 || strcmp(op, "!=") == 0)
		return TR_NE;
	if (strcmp(op, "<") == 0)
		return TR_LT;
	if (strcmp(op, "<=") == 0)
		return TR_LE;
	if (strcmp(op, ">") == 0)
		return TR_GT;
	if (strcmp(op, ">=") == 0)
		return TR_GE;
	if (pg_strcasecmp(op, "is null") == 0 || pg_strcasecmp(op, "is_null") == 0)
		return TR_IS_NULL;
	if (pg_strcasecmp(op, "is not null") == 0 || pg_strcasecmp(op, "is_not_null") == 0)
		return TR_NOT_NULL;
	ereport(ERROR,
			(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
			 errmsg("unsupported graph filter comparison")));
	pg_unreachable();
}

/*
 * Reduce an exact numeric constant to an integer cut and a tie breaker.
 * Rounding to the nearest integer only changes the comparison at the cut.
 * Clamp out-of-range cuts to the nearest end of the bigint domain.
 */
static void
qual_integer(TraverseQual *qual, Numeric value)
{
	ErrorSaveContext es = {.type = T_ErrorSaveContext};
	int64		cut = numeric_int8_safe(value, (Node *) &es);

	if (es.error_occurred)
	{
		int			sign = DatumGetInt32(DirectFunctionCall2(numeric_cmp,
												NumericGetDatum(value),
												NumericGetDatum(int64_to_numeric(0))));

		cut = sign < 0 ? PG_INT64_MIN : PG_INT64_MAX;
	}
	qual->value = Int64GetDatum(cut);
	qual->integer_tie = DatumGetInt32(DirectFunctionCall2(numeric_cmp,
												 NumericGetDatum(int64_to_numeric(cut)),
												 NumericGetDatum(value)));
}

static void
bind_qual(GgcTraverseStore *store, JsonbContainer *obj)
{
	char	   *kind = qual_field(obj, "element", false);
	char	   *alias = qual_field(obj, "alias", true);
	char	   *property = qual_field(obj, "property", false);
	TraverseComparison op = qual_comparison(qual_field(obj, "op", false));
	JsonbValue	literal;
	JsonbValue *value = getKeyJsonValueFromContainer(obj, "value", 5, &literal);
	TraverseElement *element;
	Form_pg_attribute attr;
	TraverseQual *qual;
	MemoryContext old;

	if (JsonContainerSize(obj) != 3U + (alias != NULL) + (value != NULL))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("unknown graph filter field")));
	element = qual_element(store, kind, alias);
	attr = property_column(store, element, property);
	qual = MemoryContextAllocZero(store->qual_context, sizeof(TraverseQual));
	qual->attno = attr->attnum;
	qual->type = attr->atttypid;
	qual->collation = attr->attcollation;
	qual->op = op;
	qual->next = element->quals;
	element->quals = qual;
	if (op == TR_IS_NULL || op == TR_NOT_NULL)
	{
		if (value && value->type != jbvNull)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("graph null tests cannot take a non-null value")));
		return;
	}
	if (!value || value->type == jbvNull)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("graph comparison requires a non-null value"),
				 errhint("Use \"is null\" or \"is not null\" for a null test.")));

	/* Only the compiled comparison and owned constants survive setup. */
	old = MemoryContextSwitchTo(store->qual_context);
	switch (qual->type)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:
		case NUMERICOID:
		case FLOAT4OID:
		case FLOAT8OID:
			if (value->type != jbvNumeric)
				goto mismatch;
			if (GgcIntegerKeyType(qual->type))
			{
				MemoryContextSwitchTo(old);
				qual_integer(qual, value->val.numeric);
				return;
			}
			if (qual->type == NUMERICOID)
				qual->value = NumericGetDatum(DatumGetNumericCopy(NumericGetDatum(value->val.numeric)));
			else
			{
				MemoryContextSwitchTo(old);
				qual->value = DirectFunctionCall1(qual->type == FLOAT4OID ?
												  numeric_float4 : numeric_float8,
												  NumericGetDatum(value->val.numeric));
				return;
			}
			break;
		case TEXTOID:
		case VARCHAROID:
		case BPCHAROID:
			if (value->type != jbvString)
				goto mismatch;
			qual->value = PointerGetDatum(cstring_to_text_with_len(value->val.string.val,
																  value->val.string.len));
			break;
		case BOOLOID:
			if (value->type != jbvBool)
				goto mismatch;
			qual->value = BoolGetDatum(value->val.boolean);
			break;
		default:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("unsupported graph property type for comparison")));
	}
	MemoryContextSwitchTo(old);
	return;

mismatch:
	ereport(ERROR,
			(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
			 errmsg("graph filter value does not match the property type")));
}

static MemoryContext
qual_scratch(GgcTraverseStore *store)
{
	if (!store->qual_scratch)
		store->qual_scratch = AllocSetContextCreate(store->context,
													"Graph property scratch",
													ALLOCSET_SMALL_SIZES);
	return store->qual_scratch;
}

void
GgcTraverseSetQuals(GgcTraverseStore *store, Jsonb *filters, Size budget)
{
	MemoryContext old;
	uint32		n;

	if (store->qual_context)
	{
		for (int i = 0; i < store->nvertices; i++)
			store->vertices[i].quals = NULL;
		for (int i = 0; i < store->nedges; i++)
			store->edges[i].quals = NULL;
		MemoryContextDelete(store->qual_context);
		store->qual_context = NULL;
	}
	/* Existing bindings retain their tokens, not their visibility answers. */
	if (store->visible)
		MemSet(store->visible, 0, store->nvisible * sizeof(VisibleVertex));
	for (uint32 i = 0; i < store->ntokens; i++)
		store->tokens[i]->visible = false;
	store->weight_validated = false;
	if (!filters)
		return;
	if (!JB_ROOT_IS_ARRAY(filters) || JB_ROOT_IS_SCALAR(filters))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("graph filters must be a JSON array")));
	n = JB_ROOT_COUNT(filters);
	if (!n)
		return;
	if (VARSIZE(filters) > budget ||
		n > (budget - VARSIZE(filters)) / sizeof(TraverseQual))
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("graph property filters exceed the traversal memory budget")));

	store->qual_context = AllocSetContextCreate(store->context,
											   "Graph property filters",
											   ALLOCSET_SMALL_SIZES);
	old = MemoryContextSwitchTo(qual_scratch(store));
	for (uint32 i = 0; i < n; i++)
	{
		JsonbValue *item = getIthJsonbValueFromContainer(&filters->root, i);

		CHECK_FOR_INTERRUPTS();
		if (!item || item->type != jbvBinary || !JsonContainerIsObject(item->val.binary.data))
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("each graph filter must be a JSON object")));
		bind_qual(store, item->val.binary.data);
		MemoryContextReset(store->qual_scratch);
	}
	MemoryContextSwitchTo(old);
}

/* Only native type comparisons. No operator lookup or expression execution. */
static int
property_compare(GgcTraverseStore *store, const TraverseQual *qual, Datum value)
{
	MemoryContext old;
	int			result;

	switch (qual->type)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:
			{
				int64		a = GgcIntegerKeyValue(value, qual->type);
				int64		b = DatumGetInt64(qual->value);

				return a < b ? -1 : a > b ? 1 : qual->integer_tie;
			}
		case FLOAT4OID:
			return float4_cmp_internal(DatumGetFloat4(value), DatumGetFloat4(qual->value));
		case FLOAT8OID:
			return float8_cmp_internal(DatumGetFloat8(value), DatumGetFloat8(qual->value));
		case BOOLOID:
			return (int) DatumGetBool(value) - (int) DatumGetBool(qual->value);
		case NUMERICOID:
		case TEXTOID:
		case VARCHAROID:
		case BPCHAROID:
			/* Keep detoasting and collation work local to this comparison. */
			old = MemoryContextSwitchTo(store->qual_scratch);
			result = DatumGetInt32(DirectFunctionCall2Coll(
									   qual->type == NUMERICOID ? numeric_cmp :
									   qual->type == BPCHAROID ? bpcharcmp : bttextcmp,
									   qual->collation, value, qual->value));
			MemoryContextSwitchTo(old);
			MemoryContextReset(store->qual_scratch);
			return result;
		default:
			elog(ERROR, "unexpected graph comparison type");
	}
	pg_unreachable();
}

static bool
element_matches(GgcTraverseStore *store, TraverseElement *element)
{
	for (TraverseQual *qual = element->quals; qual; qual = qual->next)
	{
		bool		isnull;
		Datum		value = slot_getattr(element->slot, qual->attno, &isnull);
		int			cmp;

		if (qual->op == TR_IS_NULL || qual->op == TR_NOT_NULL)
		{
			if (isnull != (qual->op == TR_IS_NULL))
				return false;
			continue;
		}
		if (isnull)
			return false;
		cmp = property_compare(store, qual, value);
		if ((qual->op == TR_EQ && cmp != 0) ||
			(qual->op == TR_NE && cmp == 0) ||
			(qual->op == TR_LT && cmp >= 0) ||
			(qual->op == TR_LE && cmp > 0) ||
			(qual->op == TR_GT && cmp <= 0) ||
			(qual->op == TR_GE && cmp < 0))
			return false;
	}
	return true;
}

/* Return a negative sentinel on an unrepresentable weight. An edge with
 * filtered or missing endpoints is not part of the traversable graph. */
static double
read_weight(GgcTraverseStore *store, TupleTableSlot *slot)
{
	bool		isnull;
	Datum		value = slot_getattr(slot, store->weight_attno, &isnull);

	if (isnull)
		return -1;
	if (GgcIntegerKeyType(store->weight_type))
		return (double) GgcIntegerKeyValue(value, store->weight_type);
	if (store->weight_type == FLOAT8OID)
		return DatumGetFloat8(value);
	if (store->weight_type == FLOAT4OID)
		return (double) DatumGetFloat4(value);
	else
	{
		ErrorSaveContext es = {.type = T_ErrorSaveContext};
		MemoryContext old;
		char	   *str;
		Datum		result;
		bool		ok;

		Assert(store->weight_type == NUMERICOID);
		old = MemoryContextSwitchTo(store->qual_scratch);
		str = DatumGetCString(DirectFunctionCall1(numeric_out, value));
		ok = DirectInputFunctionCallSafe(float8in, str, InvalidOid, -1,
										 (Node *) &es, &result);
		MemoryContextSwitchTo(old);
		MemoryContextReset(store->qual_scratch);
		return ok ? DatumGetFloat8(result) : -1;
	}
}

static void
check_weight(double weight)
{
	if (weight < 0 || !isfinite(weight))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("graph edge weight must be non-null, finite and nonnegative")));
}

static double
edge_weight(GgcTraverseStore *store, TupleTableSlot *slot)
{
	double		weight = read_weight(store, slot);

	check_weight(weight);
	return weight;
}

/*
 * An invalid weight outside the explored prefix could invalidate early
 * termination. Check the whole snapshot before returning the first result.
 * Only suspect rows need vertex probes. All eligibility checks use the
 * same store, predicates and snapshot as subsequent endpoint probes.
 */
static void
validate_weights(GgcTraverseStore *store)
{
	TraverseElement *edge = store->edges;
	TupleTableSlot *slot = edge->slot;
	MemoryContext old = MemoryContextSwitchTo(store->context);
	TableScanDesc scan = table_beginscan(edge->rel, store->snapshot, 0, NULL, 0);

	while (table_scan_getnextslot(scan, ForwardScanDirection, slot))
	{
		bool		isnull;
		Datum		value;
		double		weight;
		int64		src;
		int64		dst;

		CHECK_FOR_INTERRUPTS();
		if (edge->quals && !element_matches(store, edge))
			continue;
		if (store->edge_filter)
		{
			int64		id;

			value = slot_getattr(slot, edge->key.attno, &isnull);
			if (isnull)
				elog(ERROR, "null graph edge identity");
			id = GgcIntegerKeyValue(value, edge->key.type);
			if (!hash_search(store->edge_filter, &id, HASH_FIND, NULL))
				continue;
		}
		weight = read_weight(store, slot);
		if (weight >= 0 && isfinite(weight))
			continue;
		value = slot_getattr(slot, edge->src.attno, &isnull);
		if (isnull)
			continue;
		src = GgcIntegerKeyValue(value, edge->src.type);
		value = slot_getattr(slot, edge->dst.attno, &isnull);
		if (isnull)
			continue;
		dst = GgcIntegerKeyValue(value, edge->dst.type);
		if (GgcTraverseVertexExists(store, src) && GgcTraverseVertexExists(store, dst))
			check_weight(weight);
	}
	ExecClearTuple(slot);
	table_endscan(scan);
	store->weight_validated = true;
	MemoryContextSwitchTo(old);
}

void
GgcTraverseSetWeight(GgcTraverseStore *store, const char *property)
{
	MemoryContext old;
	Form_pg_attribute attr;

	if (store->identities)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("weighted graph traversal requires a single edge element")));
	old = MemoryContextSwitchTo(qual_scratch(store));
	attr = property_column(store, store->edges, property);
	store->weight_attno = attr->attnum;
	store->weight_type = attr->atttypid;
	MemoryContextSwitchTo(old);
	MemoryContextReset(store->qual_scratch);
	if (!GgcIntegerKeyType(store->weight_type) && store->weight_type != NUMERICOID &&
		store->weight_type != FLOAT4OID && store->weight_type != FLOAT8OID)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("graph edge weight requires a numeric property")));
	validate_weights(store);
}

/* These are hints for search order, never proofs of absence. The store
 * has checked SELECT and rejected RLS before statistics are consulted.
 * Do not load sample values or invoke selectivity functions. */
static double
element_rows(TraverseElement *element)
{
	double		rows = element->rel->rd_rel->reltuples;

	return isfinite(rows) && rows >= 0 ? rows : 1000;
}

static double
endpoint_fanout(TraverseElement *edge, TraverseProbe *probe, double rows,
				TraverseElement *vertex)
{
	HeapTuple	tuple;
	double		ndistinct = 0;

	tuple = SearchSysCache3(STATRELATTINH,
							ObjectIdGetDatum(RelationGetRelid(edge->rel)),
							Int16GetDatum(probe->attno), BoolGetDatum(false));
	if (HeapTupleIsValid(tuple))
	{
		Form_pg_statistic stats = (Form_pg_statistic) GETSTRUCT(tuple);

		ndistinct = stats->stadistinct;
		if (ndistinct < 0)
			ndistinct = -ndistinct * rows;
		ReleaseSysCache(tuple);
	}
	if (!isfinite(ndistinct) || ndistinct <= 0)
		ndistinct = Min(200.0, element_rows(vertex));
	return rows / Max(1.0, Min(rows, ndistinct));
}

void
GgcTraverseEstimate(GgcTraverseStore *store, GgcSearchDir direction,
					double *vertices, double *edges,
					double *fanout, double *reverse_fanout)
{
	double		nvertices = 0;
	double		nedges = 0;
	double		out = 0;
	double		in = 0;

	check_direction(direction);
	for (int i = 0; i < store->nvertices; i++)
		nvertices += element_rows(&store->vertices[i]);
	for (int i = 0; i < store->nedges; i++)
	{
		TraverseElement *edge = &store->edges[i];
		double		rows = element_rows(edge);

		nedges += rows;
		out += endpoint_fanout(edge, &edge->src, rows, edge->source);
		in += endpoint_fanout(edge, &edge->dst, rows, edge->destination);
	}
	*vertices = nvertices;
	*edges = nedges;
	if (direction == GGC_DIR_BOTH)
		*fanout = *reverse_fanout = Max(1.0, out + in);
	else
	{
		*fanout = Max(1.0, direction == GGC_DIR_IN ? in : out);
		*reverse_fanout = Max(1.0, direction == GGC_DIR_IN ? out : in);
	}
}
