/*
 * Batch inputs are endpoint sets. All returned paths still belong to one
 * ordered (start, end) pair. Never aggregate quotas across distinct pairs.
 */
typedef struct EndpointSet
{
	int64	   *keys;
	int			n;
	HTAB	   *members;
} EndpointSet;

static void
batch_keys(GgcTraverseRequest *r, ArrayType *array, EndpointSet *set)
{
	HASHCTL		ctl = {0};
	ArrayIterator it;
	Datum		item;
	bool		isnull;
	int			n = ArrayGetNItems(ARR_NDIM(array), ARR_DIMS(array));

	if (ARR_NDIM(array) > 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("graph batch endpoints must be a one-dimensional array")));
	if ((Size) n > r->budget / 160)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("graph batch endpoints exceed the traversal memory budget")));
	ctl.keysize = sizeof(int64);
	ctl.entrysize = sizeof(GraphTarget);
	ctl.hcxt = CurrentMemoryContext;
	set->members = hash_create("Graph batch endpoints", 32, &ctl,
							   HASH_BLOBS | HASH_ELEM | HASH_CONTEXT);
	set->keys = palloc_array(int64, Max(n, 1));
	it = array_create_iterator(array, 0, NULL);
	while (array_iterate(it, &item, &isnull))
	{
		int64		id;
		GraphTarget *entry;
		bool		found;

		CHECK_FOR_INTERRUPTS();
		if (isnull)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("graph batch endpoint cannot be null")));
		id = DatumGetInt64(item);
		if (!GgcTraverseVertexExists(r->store, id))
			continue;
		entry = hash_search(set->members, &id, HASH_ENTER, &found);
		if (!found)
		{
			entry->source = -1;
			set->keys[set->n++] = id;
		}
	}
	array_free_iterator(it);
}

static bool
batch_contains(GgcTraverseRequest *r, int64 id)
{
	PathOutput *out = r->opaque;

	return hash_search(out->wanted, &id, HASH_FIND, NULL) != NULL;
}

static bool
batch_done(GgcTraverseRequest *r)
{
	PathOutput *out = r->opaque;

	return out->remaining == 0;
}

static void
run_batch(FunctionCallInfo fcinfo, GgcTraverseRequest *r, GraphPathStats *stats)
{
	PathOutput *out = r->opaque;
	EndpointSet left = {0};
	EndpointSet right = {0};
	bool		all = PG_ARGISNULL(3);
	GgcBatchCost cost;
	GgcBatchRoute plan = GGC_BATCH_FORWARD;

	stats->batches++;
	batch_keys(r, PG_GETARG_ARRAYTYPE_P(2), &left);
	if (!all)
		batch_keys(r, PG_GETARG_ARRAYTYPE_P(3), &right);
	if (!left.n || (!all && !right.n))
		return;

	if (!all)
	{
		GgcBatchEstimate(r, &cost);
		plan = GgcBatchChoose(r, &cost, left.n, right.n, true);
		if (plan == GGC_BATCH_REVERSE)
		{
			EndpointSet temp = left;

			left = right;
			right = temp;
			out->reverse = true;
			stats->reversed++;
			if (r->direction != GGC_DIR_BOTH)
				r->direction = r->direction == GGC_DIR_OUT ? GGC_DIR_IN : GGC_DIR_OUT;
			GgcBatchEstimate(r, &cost);
			plan = GGC_BATCH_FORWARD;
		}
	}
	out->wanted = right.members;
	r->targets = right.keys;
	r->ntargets = right.n;
	for (int i = 0; i < left.n; i++)
	{
		GgcBatchRoute next = plan;

		CHECK_FOR_INTERRUPTS();
		r->start = left.keys[i];
		/* Reprice only work that has not started. Neither the direction
		 * nor the pair owner can change after a result has been emitted. */
		if (!all && right.n > 1 && cost.forward_index && cost.backward_index &&
			r->kind != GGC_SEARCH_PATHS && r->min_depth <= 1 && r->k == 1 &&
			(r->max_depth < 0 || r->max_depth > 1))
		{
			GgcBatchCost actual = cost;

			actual.forward = GgcTraverseSampleFanout(r->store, r->start, r->direction,
													 cost.forward);
			stats->probes++;
			next = GgcBatchChoose(r, &actual, 1, right.n, false);
			if (next != plan)
				stats->adjusted++;
		}
		r->has_target = !all && (right.n == 1 || next == GGC_BATCH_PAIRS);
		r->is_target = NULL;
		r->targets_done = NULL;
		if (r->has_target)
		{
			for (int j = 0; j < right.n; j++)
			{
				CHECK_FOR_INTERRUPTS();
				r->target = right.keys[j];
				stats->pairs++;
				run_search(r, PATH_BATCH, stats);
			}
		}
		else
		{
			if (!all)
			{
				out->source = i;
				out->remaining = right.n;
				r->is_target = batch_contains;
				if (r->kind != GGC_SEARCH_PATHS)
					r->targets_done = batch_done;
			}
			stats->shared++;
			run_search(r, PATH_BATCH, stats);
		}
	}
}
