/* Shared live-memory accounting and iterative witness buffers for the
 * unweighted and weighted graph searches.  The request owns the context. */
typedef struct Traverse
{
	GgcTraverseRequest *req;
	Size		used;
	int64	   *vertices;
	int64	   *edges;
	int			capacity;
} Traverse;

/* Account live array payload, including neighbor lists held across calls.
 * The caller owns the workspace and releases it even on ERROR or LIMIT. */
static void
traverse_charge(Traverse *t, Size bytes)
{
	if (bytes > t->req->budget - t->used)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("graph traversal exceeded its memory budget"),
				 errhint("Increase work_mem or restrict the path search.")));
	t->used += bytes;
}

static void *
traverse_grow(Traverse *t, void *data, int old, int count, Size width)
{
	Assert(count > old && old >= 0);
	if ((Size) count > MaxAllocSize / width)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("graph traversal array is too large")));
	traverse_charge(t, (count - old) * width);
	return data ? repalloc(data, count * width) : palloc(count * width);
}

/* Every doubling is of an allocation of at least sizeof(int) per entry,
 * bounded by MaxAllocSize.  No size depends on a user-provided depth. */
static void
traverse_buffers(Traverse *t, int depth)
{
	int			old = t->capacity;
	int			size = old ? old : 16;

	while (size <= depth)
		size *= 2;
	t->vertices = traverse_grow(t, t->vertices, old, size, sizeof(int64));
	t->edges = traverse_grow(t, t->edges, old, size, sizeof(int64));
	t->capacity = size;
}
