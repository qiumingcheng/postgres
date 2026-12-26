\set ECHO none
BEGIN;
SET LOCAL client_min_messages=warning;
SET LOCAL jit=off;
CREATE SCHEMA ggc_sequences;
SET LOCAL search_path=ggc_sequences,pg_catalog;
CREATE TABLE people(id bigint PRIMARY KEY, active boolean);
CREATE TABLE places(id int PRIMARY KEY, stars int);
CREATE TABLE tickets(id bigint PRIMARY KEY, src bigint, dst bigint,
                     price numeric, distance float8, tag text, hidden int);
CREATE TABLE entries(id smallint PRIMARY KEY, src bigint, dst int);
CREATE TABLE exits(id smallint PRIMARY KEY, src int, dst bigint);
CREATE TABLE fan_edges(id int PRIMARY KEY, src bigint, dst bigint);
INSERT INTO people SELECT i,i<>3 FROM generate_series(1,128) i;
INSERT INTO places VALUES (1,1),(2,3),(3,5);
INSERT INTO tickets VALUES
 (10,1,4,10,10,'express',0),(11,1,2,3.25,3.25,'local',1),
 (12,1,2,2.5,2.5,'local',2),(13,2,4,0,0,'local',3),
 (14,2,3,5,5,'local',4),(15,3,4,0.5,0.5,'local',5),
 (16,4,1,1,1,NULL,6);
-- Entry and exit have overlapping IDs. The two entries at person 1 are
-- distinct edges. One period is person -> place -> the next person.
INSERT INTO entries VALUES (1,1,1),(2,2,2),(3,3,3),(4,1,1);
INSERT INTO exits VALUES (1,1,2),(2,2,3),(3,3,1);
CREATE INDEX ON tickets(src);
CREATE INDEX ON tickets(dst);
-- A ring with 128 parallel edges added at one source. Both endpoint
-- columns have 128 distinct values, but source 1 has actual fanout 129.
INSERT INTO fan_edges SELECT i,i,i%128+1 FROM generate_series(1,128) i;
INSERT INTO fan_edges SELECT i,1,2 FROM generate_series(129,256) i;
CREATE INDEX ON fan_edges(src);
CREATE INDEX ON fan_edges(dst);
ANALYZE people;
ANALYZE fan_edges;
CREATE PROPERTY GRAPH g VERTEX TABLES(
 people AS person KEY(id) PROPERTIES (active),
 places AS place KEY(id) PROPERTIES (stars))
 EDGE TABLES(
 tickets AS ride KEY(id) SOURCE KEY(src) REFERENCES person(id)
  DESTINATION KEY(dst) REFERENCES person(id)
  PROPERTIES (price AS fare,distance,tag,price+1 AS surcharge),
 entries AS enter_at KEY(id) SOURCE KEY(src) REFERENCES person(id)
  DESTINATION KEY(dst) REFERENCES place(id) NO PROPERTIES,
 exits AS leave_at KEY(id) SOURCE KEY(src) REFERENCES place(id)
  DESTINATION KEY(dst) REFERENCES person(id) NO PROPERTIES,
 fan_edges AS fan KEY(id) SOURCE KEY(src) REFERENCES person(id)
  DESTINATION KEY(dst) REFERENCES person(id) NO PROPERTIES);

-- Filter before ranking. The direct service is excluded, so both
-- parallel first legs of the two-hop service are equally short.
DO $$
DECLARE chosen bigint[][];
BEGIN
 SELECT array_agg(edge_ids ORDER BY edge_ids) INTO chosen
 FROM graph_paths('g','ride',1,4,1,3,'all_shortest','walk','out',1,
   '[{"element":"edge","property":"tag","op":"=","value":"local"},
     {"element":"vertex","property":"active","op":"=","value":true}]');
 IF chosen IS DISTINCT FROM ARRAY[[11,13],[12,13]]::bigint[] THEN
   RAISE EXCEPTION 'wrong filtered shortest paths: %',chosen;
 END IF;
 IF NOT EXISTS (SELECT FROM graph_paths('g','ride',4,1,1,1,'paths','walk','out',1,
     '[{"element":"edge","property":"tag","op":"is null"}]') WHERE edge_ids=ARRAY[16]::bigint[]) OR
    EXISTS (SELECT FROM graph_paths('g','ride',3,NULL,0,0,'paths','walk','out',1,
     '[{"element":"vertex","property":"active","op":"=","value":true}]')) THEN
   RAISE EXCEPTION 'NULL property or zero-hop start filter lost';
 END IF;
 IF EXISTS (SELECT FROM graph_pattern_paths('g',ARRAY['enter_at','leave_at'],
   'person',1,'person',2,1,2,'shortest','walk','out',1,
   '[{"element":"vertex","alias":"place","property":"stars","op":">=","value":1.5}]')) OR
    (SELECT count(*) FROM graph_pattern_paths('g',ARRAY['enter_at','leave_at'],
   'person',1,'person',2,1,2,'all_shortest','walk','out',1,
   '[{"element":"vertex","alias":"place","property":"stars","op":"<","value":1.5}]'))<>2 THEN
   RAISE EXCEPTION 'intermediate vertex filter or fractional comparison lost';
 END IF;
END $$;

-- One period can end only on a person. Vertex groups share one boundary,
-- edge groups do not. Check both directions of the bag comparison.
DO $$
DECLARE mismatch boolean;
BEGIN
 WITH got AS MATERIALIZED (
   SELECT * FROM graph_sequence_paths('g',ARRAY['enter_at','leave_at'],ARRAY['out','out'],
     'person',1,NULL,NULL,2,2,'paths','acyclic',1,NULL)
 ), want AS (
   SELECT 1::bigint,3::bigint,4,ARRAY[1,1,2,2,3]::bigint[],ARRAY[i,1,2,2]::bigint[],
          ARRAY['person','place','person','place','person'],
          ARRAY['enter_at','leave_at','enter_at','leave_at'],
          ARRAY[[1,1,2],[2,2,3]]::bigint[],ARRAY[[i,1],[2,2]]::bigint[]
   FROM (VALUES(1),(4)) x(i)
 )
 SELECT EXISTS (TABLE got EXCEPT ALL TABLE want) OR
        EXISTS (TABLE want EXCEPT ALL TABLE got) INTO mismatch;
 IF mismatch THEN RAISE EXCEPTION 'wrong complete groups or typed identities'; END IF;
 IF NOT EXISTS (SELECT FROM graph_sequence_paths('g',ARRAY['enter_at','leave_at'],
   ARRAY['out','out'],'person',1,'person',1,0,0,'paths','walk',1,NULL)
   WHERE hops=0 AND vertex_ids=ARRAY[1]::bigint[] AND vertex_elements=ARRAY['person']
     AND vertex_groups='{}'::bigint[] AND edge_groups='{}'::bigint[]) OR
    EXISTS (SELECT FROM graph_sequence_paths('g',ARRAY['enter_at','leave_at'],
   ARRAY['out','out'],'person',1,'place',1,0,2,'shortest','walk',1,NULL)) THEN
   RAISE EXCEPTION 'incorrect zero or incomplete repetition';
 END IF;
 IF (SELECT count(*) FROM graph_sequence_paths('g',ARRAY['enter_at','enter_at'],
   ARRAY['out','in'],'person',1,'person',1,1,1,'paths','trail',1,NULL))<>2 OR
    (SELECT count(*) FROM graph_sequence_paths('g',ARRAY['enter_at','leave_at'],
   ARRAY['out','out'],'person',1,'person',1,1,NULL,'all_shortest','simple',1,NULL)
   WHERE hops=6)<>2 OR
    EXISTS (SELECT FROM graph_sequence_paths('g',ARRAY['enter_at','leave_at'],
   ARRAY['out','out'],'person',1,NULL,NULL,4,4,'paths','simple',1,NULL)) THEN
   RAISE EXCEPTION 'edge reuse, closure or cross-period uniqueness failed';
 END IF;
 IF (SELECT array_agg(hops ORDER BY hops) FROM graph_sequence_paths('g',
   ARRAY['enter_at','leave_at'],ARRAY['out','out'],'person',1,'person',2,
   2,NULL,'shortest_k','walk',3,NULL)) IS DISTINCT FROM ARRAY[8,8,8] OR
    EXISTS (SELECT FROM graph_sequence_paths('g',ARRAY['enter_at','leave_at'],
   ARRAY['out','out'],'person',1,'person',3,1,NULL,'reachable','walk',1,
   '[{"alias":"place","element":"vertex","property":"stars","op":">","value":2}]')) THEN
   RAISE EXCEPTION 'minimum periods, K or intermediate filter lost';
 END IF;
END $$;

-- Duplicate endpoints do not multiply results. The shortest distances
-- and tie multiplicities are independent for each ordered source/target.
DO $$
DECLARE mismatch boolean;
BEGIN
 WITH got AS MATERIALIZED (
   SELECT * FROM graph_batch_paths('g','ride',ARRAY[1,2,1,999],ARRAY[3,4,4],
     1,NULL,'all_shortest','walk','out',1,NULL)
 ), want AS (
   VALUES (1::bigint,3::bigint,2,ARRAY[1,2,3]::bigint[],ARRAY[11,14]::bigint[]),
          (1,3,2,ARRAY[1,2,3],ARRAY[12,14]),(1,4,1,ARRAY[1,4],ARRAY[10]),
          (2,3,1,ARRAY[2,3],ARRAY[14]),(2,4,1,ARRAY[2,4],ARRAY[13])
 )
 SELECT EXISTS (TABLE got EXCEPT ALL TABLE want) OR
        EXISTS (TABLE want EXCEPT ALL TABLE got) INTO mismatch;
 IF mismatch THEN RAISE EXCEPTION 'wrong per-pair shortest witnesses'; END IF;
 IF EXISTS (SELECT FROM graph_batch_paths('g','ride',ARRAY[1],'{}',0,2,
   'paths','walk','out',1,NULL)) OR
    EXISTS (SELECT FROM graph_batch_paths('g','ride','{}',NULL,0,2,
   'paths','walk','out',1,NULL)) OR
    (SELECT count(*) FROM graph_batch_paths('g','ride',ARRAY[1,1],NULL,0,1,
   'paths','walk','out',1,'[{"element":"edge","property":"fare","op":"<","value":4}]'))<>3 THEN
   RAISE EXCEPTION 'empty endpoint sets or unrestricted targets misinterpreted';
 END IF;
END $$;

-- Weights choose two legs instead of the one-hop express service.
-- A zero-cost leg is a real edge. Excluding free legs changes the winner.
DO $$ BEGIN
 IF NOT EXISTS (SELECT FROM graph_weighted_path('g','ride',1,4,'fare','out',NULL)
    WHERE total_weight=2.5 AND hops=2 AND edge_ids=ARRAY[12,13]::bigint[]) OR
    NOT EXISTS (SELECT FROM graph_weighted_path('g','ride',4,1,'distance','in',NULL)
    WHERE total_weight=2.5 AND edge_ids=ARRAY[13,12]::bigint[]) OR
    NOT EXISTS (SELECT FROM graph_weighted_path('g','ride',1,4,'fare','out',
      '[{"element":"edge","property":"fare","op":">","value":0}]')
    WHERE total_weight=8 AND edge_ids=ARRAY[12,14,15]::bigint[]) OR
    NOT EXISTS (SELECT FROM graph_weighted_path('g','ride',1,1,'fare','out',NULL)
    WHERE total_weight=0 AND hops=0 AND edge_ids='{}'::bigint[]) THEN
   RAISE EXCEPTION 'wrong weighted path or prefilter';
 END IF;
END $$;

-- Invalid filters never fall back to a hidden backing column or execute
-- a graph expression. Check SQLSTATE so an unrelated error cannot pass.
CREATE FUNCTION pg_temp.expect_error(q text, wanted text)
RETURNS void LANGUAGE plpgsql AS $$
BEGIN
 BEGIN
   EXECUTE 'SELECT * FROM '||q;
 EXCEPTION WHEN OTHERS THEN
   IF SQLSTATE<>wanted THEN RAISE; END IF;
   RETURN;
 END;
 RAISE EXCEPTION 'expected SQLSTATE % for %',wanted,q;
END $$;
DO $$
DECLARE f text; state text;
BEGIN
 FOR f,state IN VALUES
   ('{"element":"edge","property":"fare","op":"=","value":1}', '22023'),
   ('[{"element":"edge","property":"fare","op":"=","value":"1"}]', '22023'),
   ('[{"element":"edge","property":"hidden","op":"=","value":0}]', '42703'),
   ('[{"element":"edge","property":"price","op":"=","value":0}]', '42703'),
   ('[{"element":"edge","property":"surcharge","op":"=","value":0}]', '0A000'),
   ('[{"element":"edge","property":"tag","op":"like","value":"%"}]', '22023'),
   ('[{"element":"edge","property":"tag","op":"is null","extra":true}]', '22023')
 LOOP
   PERFORM pg_temp.expect_error(format(
     $q$graph_paths('g','ride',1,4,1,3,'paths','walk','out',1,%L::jsonb)$q$,f),state);
 END LOOP;
 PERFORM pg_temp.expect_error(
   $q$graph_weighted_path('g','ride',1,4,'hidden','out',NULL)$q$,'42703');
 PERFORM pg_temp.expect_error(
   $q$graph_weighted_path('g','ride',1,4,'tag','out',NULL)$q$,'0A000');
 PERFORM pg_temp.expect_error(
   $q$graph_sequence_paths('g','{enter_at,leave_at}','{out}','person',1,NULL,NULL,
     1,1,'paths','walk',1,NULL)$q$,'22023');
 PERFORM pg_temp.expect_error(
   $q$graph_sequence_paths('g','{enter_at,leave_at}','{out,out}','person',1,NULL,NULL,
     1,2147483647,'paths','walk',1,NULL)$q$,'54000');
 PERFORM pg_temp.expect_error(
   $q$graph_batch_paths('g','ride','{1,NULL}','{2}',1,2,'paths','walk','out',1,NULL)$q$,'22023');
END $$;

-- Validate all traversable edges before returning even a zero-hop answer.
-- A dangling edge is not traversable. A valid filter can exclude a bad edge.
SAVEPOINT weights;
INSERT INTO tickets VALUES (20,5,6,-1,'Infinity','bad'),(21,99,999,-1,-1,'local');
DO $$ BEGIN
 PERFORM pg_temp.expect_error(
   $q$graph_weighted_path('g','ride',1,1,'fare','out',NULL)$q$,'22023');
 PERFORM pg_temp.expect_error(
   $q$graph_weighted_path('g','ride',1,4,'distance','out',NULL)$q$,'22023');
 IF NOT EXISTS (SELECT FROM graph_weighted_path('g','ride',1,4,'fare','out',
   '[{"element":"edge","property":"tag","op":"=","value":"local"}]')
   WHERE total_weight=2.5) THEN RAISE EXCEPTION 'filtered negative edge affected result'; END IF;
 UPDATE tickets SET price=NULL,distance='NaN' WHERE id=20;
 PERFORM pg_temp.expect_error(
   $q$graph_weighted_path('g','ride',1,4,'fare','out',NULL)$q$,'22023');
 PERFORM pg_temp.expect_error(
   $q$graph_weighted_path('g','ride',1,4,'distance','out',NULL)$q$,'22023');
END $$;
ROLLBACK TO SAVEPOINT weights;

-- The planner sees array sizes, target presence and K. Check the counts
-- observed at execution separately. Explicit costs and a fully analyzed
-- 128-vertex ring give a reproducible estimate of two arcs per source.
SET LOCAL random_page_cost=4;
SET LOCAL cpu_index_tuple_cost=0.005;
SET LOCAL cpu_tuple_cost=0.01;
CREATE FUNCTION pg_temp.graph_explain(q text) RETURNS jsonb LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
 EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) SELECT * FROM '||q INTO p;
 RETURN p->0->'Plan';
END $$;
DO $$
DECLARE p jsonb;
BEGIN
 p := pg_temp.graph_explain($q$graph_weighted_path('g','ride',1,4,'fare','out',NULL)$q$);
 IF p->>'Graph Weighted Searches' IS DISTINCT FROM '1' OR
    p->>'Plan Rows' IS DISTINCT FROM '1' THEN
   RAISE EXCEPTION 'wrong weighted estimate or execution: %',p;
 END IF;
 p := pg_temp.graph_explain($q$graph_sequence_paths('g','{enter_at,leave_at}','{out,out}',
     'person',1,'person',3,1,2,'shortest','walk',1,NULL)$q$);
 IF p->>'Graph Repeated Sequences' IS DISTINCT FROM '1' OR
    p->>'Plan Rows' IS DISTINCT FROM '1' THEN
   RAISE EXCEPTION 'wrong repetition estimate or execution: %',p;
 END IF;
 p := pg_temp.graph_explain($q$graph_batch_paths('g','ride','{1,2}','{3,4}',1,3,
     'shortest_k','walk','out',2,NULL)$q$);
 IF p->>'Graph Batch Requests' IS DISTINCT FROM '1' OR
    p->>'Plan Rows' IS DISTINCT FROM '8' THEN
   RAISE EXCEPTION 'expected a two-by-two batch with K=2: %',p;
 END IF;
 -- Symmetric one-hop probes have identical unit cost. One reverse
 -- expansion for the sole target is cheaper than three forward searches.
 p := pg_temp.graph_explain($q$graph_batch_paths('g','fan','{1,2,3}','{2}',1,1,
     'paths','walk','both',1,NULL)$q$);
 IF p->>'Graph Reversed Batches' IS DISTINCT FROM '1' OR
    p->>'Graph Shared Searches' IS DISTINCT FROM '1' OR
    (p->>'Actual Rows')::numeric IS DISTINCT FROM 130 THEN
   RAISE EXCEPTION 'wrong reverse expansion or parallel-edge count: %',p;
 END IF;
 -- With two hops and two targets the estimated forward work is three
 -- probes. The sample at vertex 1 exceeds 64, so pairs are cheaper.
 p := pg_temp.graph_explain($q$graph_batch_paths('g','fan','{1}','{2,3}',1,2,
     'shortest','walk','out',1,NULL)$q$);
 IF p->>'Graph Fanout Probes' IS DISTINCT FROM '1' OR
    p->>'Graph Fanout Adjustments' IS DISTINCT FROM '1' OR
    p->>'Graph Pair Searches' IS DISTINCT FROM '2' OR
    (p->>'Actual Rows')::numeric IS DISTINCT FROM 2 THEN
   RAISE EXCEPTION 'wrong fanout sample or adjusted search: %',p;
 END IF;
END $$;

-- A graph grant alone does not grant table access. Re-check a prepared
-- statement across role changes and do not accept hidden properties even
-- after granting SELECT on the backing table.
SET LOCAL plan_cache_mode=force_generic_plan;
PREPARE seq_weighted(bigint) AS
 SELECT total_weight FROM graph_weighted_path('g','ride',1,$1,'fare','out',NULL);
CREATE FUNCTION pg_temp.check_weighted() RETURNS void LANGUAGE plpgsql AS $$
DECLARE cost float8;
BEGIN
 EXECUTE 'EXECUTE seq_weighted(4)' INTO cost;
 IF cost IS DISTINCT FROM 2.5::float8 THEN RAISE EXCEPTION 'wrong prepared cost: %',cost; END IF;
END $$;
DO $$ BEGIN PERFORM pg_temp.check_weighted(); END $$;
CREATE ROLE regress_ggc_sequences;
GRANT USAGE ON SCHEMA ggc_sequences TO regress_ggc_sequences;
GRANT SELECT ON g,people,entries,exits TO regress_ggc_sequences;
SET LOCAL ROLE regress_ggc_sequences;
DO $$ BEGIN
 BEGIN
   PERFORM pg_temp.check_weighted();
   RAISE EXCEPTION 'prepared weighted search bypassed the edge ACL';
 EXCEPTION WHEN insufficient_privilege THEN NULL;
 END;
 PERFORM pg_temp.expect_error(
   $q$graph_sequence_paths('g','{enter_at,leave_at}','{out,out}','person',1,NULL,NULL,
     1,1,'paths','walk',1,NULL)$q$,'42501');
END $$;
RESET ROLE;
GRANT SELECT ON tickets TO regress_ggc_sequences;
SET LOCAL ROLE regress_ggc_sequences;
DO $$ BEGIN
 PERFORM pg_temp.check_weighted();
 PERFORM pg_temp.expect_error(
   $q$graph_weighted_path('g','ride',1,4,'hidden','out',NULL)$q$,'42703');
END $$;
RESET ROLE;
REVOKE SELECT ON g FROM regress_ggc_sequences;
SET LOCAL ROLE regress_ggc_sequences;
DO $$ BEGIN
 PERFORM pg_temp.expect_error(
   $q$graph_batch_paths('g','ride','{1}','{4}',1,3,'shortest','walk','out',1,NULL)$q$,'42501');
END $$;
RESET ROLE;
DEALLOCATE seq_weighted;
ROLLBACK;
\echo graph sequence groups, prefilters, batch costing, weighted paths and ACLs: ok
