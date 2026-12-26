\set ECHO none
BEGIN;
SET LOCAL client_min_messages=warning;
SET LOCAL jit=off;
CREATE SCHEMA ggc_traverse;
SET LOCAL search_path=ggc_traverse,pg_catalog;
CREATE TABLE v(id bigint PRIMARY KEY);
CREATE TABLE e(id bigint PRIMARY KEY, src bigint, dst bigint);
INSERT INTO v VALUES (1),(2),(3),(4),(5),(-1);
-- Two parallel edges, a loop, cycles, an isolated vertex, and two dangling
-- edges. The missing vertex 99 must not connect 1 to 5 in two hops.
INSERT INTO e VALUES
 (10,1,2),(11,1,2),(12,2,3),(13,3,1),(14,2,2),
 (15,1,3),(16,3,4),(17,2,4),(-8,-1,1),(18,1,99),(19,99,5),
 (20,NULL,5),(21,1,NULL);
CREATE INDEX e_out ON e(src) INCLUDE(id,dst);
CREATE INDEX e_in ON e(dst) INCLUDE(id,src);
CREATE PROPERTY GRAPH g VERTEX TABLES(v KEY(id)) EDGE TABLES(e AS links KEY(id)
 SOURCE KEY(src) REFERENCES v(id) DESTINATION KEY(dst) REFERENCES v(id));

-- Independent reference. Build an arc for each allowed orientation of a
-- visible edge. An undirected self-loop produces one arc, not two.
CREATE FUNCTION pg_temp.check_paths(first_id bigint, last_id bigint,
 lo int, hi int, kind text, usage_mode text, dir text, k int DEFAULT 1)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE depth_limit int; mismatch boolean;
BEGIN
 -- Finite limits for the unbounded cases on this particular fixture:
 -- at most nine distinct edges, six vertices, or a shortest suffix after
 -- the first lo hops. In the last case a longer suffix would contain a cycle.
 depth_limit:=coalesce(hi,CASE usage_mode WHEN 'walk' THEN lo+6
                         WHEN 'trail' THEN 9 ELSE 6 END);
 WITH RECURSIVE arcs(src,dst,id) AS (
    SELECT e.src,e.dst,e.id FROM e JOIN v a ON a.id=e.src JOIN v b ON b.id=e.dst
     WHERE dir IN ('out','both')
    UNION ALL
    SELECT e.dst,e.src,e.id FROM e JOIN v a ON a.id=e.src JOIN v b ON b.id=e.dst
     WHERE dir='in' OR (dir='both' AND e.src<>e.dst)
 ), walks(endpoint,n,vertices,edges,closed) AS (
    SELECT id,0,ARRAY[id],ARRAY[]::bigint[],false FROM v WHERE id=first_id
    UNION ALL
    SELECT a.dst,w.n+1,array_append(w.vertices,a.dst),array_append(w.edges,a.id),
           usage_mode='simple' AND a.dst=first_id
    FROM walks w JOIN arcs a ON a.src=w.endpoint
    WHERE NOT w.closed AND w.n<depth_limit AND
     CASE usage_mode
      WHEN 'walk' THEN true
      WHEN 'trail' THEN a.id<>ALL(w.edges)
      WHEN 'acyclic' THEN a.dst<>ALL(w.vertices)
      WHEN 'simple' THEN a.dst=first_id OR a.dst<>ALL(w.vertices)
     END
 ), eligible AS MATERIALIZED (
    SELECT *,row_number() OVER by_depth AS rn,dense_rank() OVER by_depth AS grp
    FROM walks WHERE n>=lo AND (last_id IS NULL OR endpoint=last_id)
    WINDOW by_depth AS (PARTITION BY endpoint ORDER BY n)
 ), wanted AS MATERIALIZED (
    SELECT endpoint,n FROM eligible WHERE
     CASE kind
      WHEN 'paths' THEN true
      WHEN 'reachable' THEN rn=1
      WHEN 'shortest' THEN rn=1
      WHEN 'all_shortest' THEN grp=1
      WHEN 'shortest_k' THEN rn<=k
      WHEN 'shortest_groups' THEN grp<=k
     END
 ), actual AS MATERIALIZED (
    SELECT * FROM pg_catalog.graph_paths('g'::regclass,'links',first_id,last_id,
                                         lo,hi,kind,usage_mode,dir,k)
 )
 -- Any witness may break a tie. First validate every complete returned
 -- path including edge identity and multiplicity, then require exactly
 -- the right number of witnesses at every distance for every endpoint.
 SELECT EXISTS (TABLE actual EXCEPT ALL
                SELECT first_id,endpoint,n,vertices,edges FROM eligible)
     OR EXISTS (SELECT end_vertex,hops FROM actual EXCEPT ALL TABLE wanted)
     OR EXISTS (TABLE wanted EXCEPT ALL SELECT end_vertex,hops FROM actual)
 INTO mismatch;
 IF mismatch THEN
   RAISE EXCEPTION 'path mismatch from % to %, [%..%], % % % k=%',
     first_id,last_id,lo,hi,kind,usage_mode,dir,k;
 END IF;
END $$;

DO $$
DECLARE kind text; usage_mode text; dir text; k int;
BEGIN
 FOREACH usage_mode IN ARRAY ARRAY['walk','trail','acyclic','simple'] LOOP
   FOREACH dir IN ARRAY ARRAY['out','in','both'] LOOP
     FOREACH kind IN ARRAY ARRAY['paths','reachable','shortest','all_shortest',
                                 'shortest_k','shortest_groups'] LOOP
       k:=CASE WHEN kind IN ('shortest_k','shortest_groups') THEN 2 ELSE 1 END;
       PERFORM pg_temp.check_paths(1,NULL,0,3,kind,usage_mode,dir,k);
       PERFORM pg_temp.check_paths(1,4,2,4,kind,usage_mode,dir,k);
     END LOOP;
   END LOOP;
 END LOOP;
 -- A lower bound can exclude a shorter match, even on the start vertex.
 FOREACH kind IN ARRAY ARRAY['reachable','shortest','all_shortest'] LOOP
   PERFORM pg_temp.check_paths(1,1,2,NULL,kind,'walk','out');
   PERFORM pg_temp.check_paths(1,NULL,2,NULL,kind,'walk','out');
   PERFORM pg_temp.check_paths(1,3,3,4,kind,'walk','both');
   PERFORM pg_temp.check_paths(1,5,1,NULL,kind,'walk','both');
 END LOOP;
 FOREACH usage_mode IN ARRAY ARRAY['trail','acyclic','simple'] LOOP
   PERFORM pg_temp.check_paths(1,NULL,0,NULL,'paths',usage_mode,'both');
   PERFORM pg_temp.check_paths(1,1,1,NULL,'shortest_groups',usage_mode,'out',2);
 END LOOP;
 PERFORM pg_temp.check_paths(2,2,1,1,'paths','walk','both');
 PERFORM pg_temp.check_paths(5,5,0,0,'paths','walk','out');
 PERFORM pg_temp.check_paths(5,NULL,1,2,'paths','walk','both');
 PERFORM pg_temp.check_paths(99,NULL,0,2,'paths','walk','both');
 PERFORM pg_temp.check_paths(-1,4,1,4,'all_shortest','walk','out');
 IF (SELECT count(*) FROM graph_paths('g','links',1,2,1,1,'pAtHs','TraIL','OUT',1))<>2 THEN
   RAISE EXCEPTION 'case-insensitive options lost a parallel edge';
 END IF;
END $$;

-- Only unrestricted enumeration can be infinite. A bounded quota
-- per vertex terminates on cycles even if no route leads to the target.
DO $$
BEGIN
 BEGIN
   PERFORM * FROM graph_paths('g','links',5,NULL,0,NULL,'paths','walk','out',1);
   RAISE EXCEPTION 'unbounded WALK enumeration should have been rejected';
 EXCEPTION WHEN invalid_parameter_value OR feature_not_supported THEN NULL;
 END;
 PERFORM pg_temp.check_paths(1,4,0,NULL,'shortest_k','walk','out',4);
 PERFORM pg_temp.check_paths(1,4,1,NULL,'shortest_groups','walk','out',3);
 PERFORM pg_temp.check_paths(1,5,1,NULL,'shortest_groups','walk','out',3);
END $$;

-- Check the actual choice, not only the results. For the simple single-
-- target case the outer planner must not assume 1000 witnesses.
DO $$
DECLARE q text; expected text; p jsonb;
BEGIN
 FOR q,expected IN VALUES
   ($q$'g','links',1,4,1,4,'shortest','trail','out',1$q$,'Graph Bidirectional BFS'),
   ($q$'g','links',1,4,1,4,'all_shortest','trail','out',1$q$,'Graph Bidirectional BFS'),
   ($q$'g','links',1,NULL,0,3,'reachable','walk','out',1$q$,'Graph Layered BFS'),
   ($q$'g','links',1,4,2,4,'shortest_k','trail','out',3$q$,'Graph History BFS'),
   ($q$'g','links',1,4,1,4,'paths','trail','out',1$q$,'Graph Path DFS'),
   ($q$'g','links',1,4,2,4,'paths','walk','out',1$q$,'Graph Reverse Distance Searches'),
   ($q$'g','links',99,4,1,4,'shortest','trail','out',1$q$,'Graph Missing Anchors')
 LOOP
   EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) SELECT * FROM graph_paths('||q||')' INTO p;
   p:=p->0->'Plan';
   IF p->>expected IS DISTINCT FROM '1' OR
      (q LIKE '%''shortest''%' AND p->>'Plan Rows' IS DISTINCT FROM '1') THEN
     RAISE EXCEPTION 'unexpected graph search plan: % % %',expected,q,p;
   END IF;
 END LOOP;
END $$;
-- A partial reverse layer must never reject legitimate paths. Force the
-- optional search to abandon the layer without exhausting the DFS budget.
SAVEPOINT incomplete;
SET LOCAL work_mem='64kB';
INSERT INTO e SELECT 1100+n,3,4 FROM generate_series(1,150) n;
DO $$ BEGIN
 PERFORM pg_temp.check_paths(1,4,2,3,'paths','walk','out');
END $$;
ROLLBACK TO SAVEPOINT incomplete;

-- The edge alias comes from the graph catalog, not the backing table name.
DO $$ BEGIN
 PERFORM * FROM graph_paths('g','e',1,NULL,1,2,'paths','walk','out',1);
 RAISE EXCEPTION 'accepted a table name with no matching edge alias';
EXCEPTION WHEN undefined_object THEN NULL;
END $$;

-- With only one direction indexed, BOTH must still see all edges once.
-- Dropping the remaining endpoint index exercises the table-scan fallback.
SAVEPOINT probes;
DROP INDEX e_in;
DO $$ BEGIN
 PERFORM pg_temp.check_paths(2,NULL,1,3,'paths','trail','both');
 PERFORM pg_temp.check_paths(4,NULL,1,NULL,'all_shortest','walk','in');
END $$;
DROP INDEX e_out;
DO $$ BEGIN
 PERFORM pg_temp.check_paths(1,4,1,3,'paths','walk','out');
 PERFORM pg_temp.check_paths(2,NULL,1,3,'paths','walk','both');
END $$;
ROLLBACK TO SAVEPOINT probes;

-- Grow both DFS history and BFS predecessor buffers, then revisit the
-- start. This component is separate from the bounded reference fixture.
SAVEPOINT deep;
INSERT INTO v SELECT generate_series(100,140);
INSERT INTO e SELECT i+1000,i,i+1 FROM generate_series(100,139) i;
INSERT INTO e VALUES(1140,140,100);
DO $$
DECLARE kind text; usage_mode text;
BEGIN
 FOREACH kind IN ARRAY ARRAY['paths','all_shortest'] LOOP
   FOREACH usage_mode IN ARRAY ARRAY['trail','acyclic','simple'] LOOP
     IF NOT EXISTS (
       SELECT FROM graph_paths('g','links',100,140,1,NULL,kind,usage_mode,'out',1)
       WHERE hops=40 AND vertex_ids=ARRAY(SELECT generate_series(100,140)::bigint)
                     AND edge_ids=ARRAY(SELECT generate_series(1100,1139)::bigint)
     ) THEN RAISE EXCEPTION 'wrong 40-hop witness for % %',kind,usage_mode; END IF;
     IF (SELECT count(*) FROM graph_paths('g','links',100,100,1,NULL,
                             kind,usage_mode,'out',1) WHERE hops=41)
        <> (CASE WHEN usage_mode='acyclic' THEN 0 ELSE 1 END) THEN
       RAISE EXCEPTION 'wrong 41-hop closure for % %',kind,usage_mode;
     END IF;
   END LOOP;
 END LOOP;
END $$;
ROLLBACK TO SAVEPOINT deep;

-- Reuse one generic plan across data changes, rollback, and role changes.
SET LOCAL plan_cache_mode=force_generic_plan;
PREPARE check_visible(bigint) AS
 SELECT count(*) FROM graph_paths('g','links',1,$1,1,1,'paths','walk','out',1);
CREATE FUNCTION pg_temp.check_visible(want bigint) RETURNS void LANGUAGE plpgsql AS $$
DECLARE n bigint;
BEGIN
 EXECUTE 'EXECUTE check_visible(2)' INTO n;
 IF n IS DISTINCT FROM want THEN RAISE EXCEPTION 'saw % edges, expected %',n,want; END IF;
END $$;
DO $$ BEGIN PERFORM pg_temp.check_visible(2); END $$;
SAVEPOINT changed;
DELETE FROM e WHERE id=10;
DO $$ BEGIN PERFORM pg_temp.check_visible(1); END $$;
INSERT INTO e VALUES(100,1,2),(101,1,2);
DO $$ BEGIN PERFORM pg_temp.check_visible(3); END $$;
DELETE FROM v WHERE id=2;
DO $$ BEGIN PERFORM pg_temp.check_visible(0); END $$;
ROLLBACK TO SAVEPOINT changed;
DO $$ BEGIN PERFORM pg_temp.check_visible(2); END $$;

CREATE ROLE regress_ggc_traverse;
GRANT USAGE ON SCHEMA ggc_traverse TO regress_ggc_traverse;
GRANT SELECT ON v,e TO regress_ggc_traverse;
CREATE FUNCTION pg_temp.expect_denied() RETURNS void LANGUAGE plpgsql AS $$
BEGIN
 EXECUTE 'EXECUTE check_visible(2)';
 RAISE EXCEPTION 'missing graph traversal permission check';
EXCEPTION WHEN insufficient_privilege THEN NULL;
END $$;
SET LOCAL ROLE regress_ggc_traverse;
DO $$ BEGIN PERFORM pg_temp.expect_denied(); END $$;
RESET ROLE;
GRANT SELECT ON g TO regress_ggc_traverse;
SET LOCAL ROLE regress_ggc_traverse;
DO $$ BEGIN PERFORM pg_temp.check_visible(2); END $$;
RESET ROLE;
REVOKE SELECT ON v FROM regress_ggc_traverse;
SET LOCAL ROLE regress_ggc_traverse;
DO $$ BEGIN PERFORM pg_temp.expect_denied(); END $$;
RESET ROLE;
GRANT SELECT ON v TO regress_ggc_traverse;
REVOKE SELECT ON e FROM regress_ggc_traverse;
SET LOCAL ROLE regress_ggc_traverse;
DO $$ BEGIN PERFORM pg_temp.expect_denied(); END $$;
RESET ROLE;
-- RLS may also be rejected outright. In no case may either hidden row
-- escape via an index probe made on behalf of a prepared statement.
GRANT SELECT ON e TO regress_ggc_traverse;
ALTER TABLE e ENABLE ROW LEVEL SECURITY;
CREATE POLICY one_edge ON e USING (id=10);
SET LOCAL ROLE regress_ggc_traverse;
DO $$ BEGIN
 PERFORM pg_temp.check_visible(1);
EXCEPTION WHEN insufficient_privilege OR feature_not_supported THEN NULL;
END $$;
RESET ROLE;
ALTER TABLE e DISABLE ROW LEVEL SECURITY;
ALTER TABLE v ENABLE ROW LEVEL SECURITY;
CREATE POLICY hide_target ON v USING (id<>2);
SET LOCAL ROLE regress_ggc_traverse;
DO $$ BEGIN
 PERFORM pg_temp.check_visible(0);
EXCEPTION WHEN insufficient_privilege OR feature_not_supported THEN NULL;
END $$;
RESET ROLE;
DEALLOCATE check_visible;
ROLLBACK;
\echo graph traversal modes, shortest witnesses, visibility and ACLs: ok
