\set ECHO none
SET client_min_messages=warning;
SET jit=off;
SET geqo=off;
SET enable_graph_btree=on;
SET graph_btree_max_candidates=8;
CREATE SCHEMA ggc_auto_chain;
SET search_path=ggc_auto_chain,public;
CREATE TABLE v(id bigint PRIMARY KEY);
CREATE TABLE e(id bigint PRIMARY KEY,src bigint NOT NULL,dst bigint NOT NULL);
CREATE TABLE f(LIKE e INCLUDING ALL);
INSERT INTO v SELECT generate_series(1,24);
INSERT INTO e VALUES
 -- Equal cardinalities, but a different singleton after each hop.
 (1,1,2),(2,2,3),(3,3,1),
 -- Branch, merge and branch again. Exact-k is not cumulative reachability.
 (4,4,5),(5,4,6),(6,5,7),(7,6,7),(8,7,8),(9,7,9),(10,8,10),(11,9,10),
 (12,10,11),(13,11,12),
 -- Self loops grow the frontier monotonically, then it becomes stationary.
 (14,13,13),(15,13,14),(16,14,14),(17,14,15),(18,15,15),
 -- Strictly shrinking frontiers, including a transition to the empty set.
 (19,18,19),(20,18,20),(21,18,21),(22,18,22),(23,18,23),
 (24,19,20),(25,20,21),(26,21,22),(27,22,23),
 -- A singleton fixed point is independent of the frontier hash strategy.
 (28,24,24);
INSERT INTO f VALUES (1,13,16),(2,14,16),(3,15,17),(4,24,17);
CREATE INDEX e_src ON e(src) INCLUDE(dst,id);
CREATE INDEX f_src ON f(src) INCLUDE(dst,id);
CREATE PROPERTY GRAPH g VERTEX TABLES(v KEY(id)) EDGE TABLES(
 e KEY(id) SOURCE KEY(src) REFERENCES v(id) DESTINATION KEY(dst) REFERENCES v(id),
 f KEY(id) SOURCE KEY(src) REFERENCES v(id) DESTINATION KEY(dst) REFERENCES v(id));
ANALYZE v;
ANALYZE e;
ANALYZE f;

-- Explain the original query, including any wrapper under test.
CREATE FUNCTION pg_temp.chain_check(q text,want bigint[],mode text,skips int DEFAULT NULL)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE p jsonb; node jsonb; r record; got bigint[]='{}'; direct boolean;
BEGIN
 EXECUTE 'EXPLAIN(ANALYZE,TIMING OFF,FORMAT JSON) '||q INTO p;
 WITH RECURSIVE plans(n) AS (SELECT p->0->'Plan' UNION ALL
   SELECT c FROM plans CROSS JOIN LATERAL jsonb_array_elements(n->'Plans') c)
 SELECT n INTO node FROM plans WHERE n->>'Custom Plan Provider'='GraphExpandFixed';
 direct:=coalesce((node->>'Graph Candidate Budget')::int=1 AND
                  (node->>'Graph Plan Candidates')::int=1 AND
                  (node->>'Graph Anchor Position')::int=0 AND
                  (node->>'Graph Enumeration Limited')::boolean AND
                  node->>'Graph Prefix Representation' LIKE 'exact-k WALK endpoint sets%',false);
 IF (mode='auto' AND (NOT direct OR p->0 ? 'Graph Route Forced' OR
                     p->0->'Plan'->>'Node Type'<>'Custom Scan')) OR
    (mode='count' AND (NOT direct OR p->0 ? 'Graph Route Forced' OR
                      p->0->'Plan'->>'Node Type'<>'Aggregate')) OR
    (mode='no_set' AND node->>'Graph Prefix Representation' LIKE 'exact-k WALK endpoint sets%') OR
    (mode='fallback' AND direct) OR (mode='ordinary' AND node IS NOT NULL) OR
    (mode='btree' AND (node IS NULL OR p->0->>'Graph Route' IS DISTINCT FROM 'btree')) THEN
   RAISE EXCEPTION 'unexpected % plan for %: %',mode,q,p;
 END IF;
 IF skips IS NOT NULL AND
    coalesce((node->>'Graph Fixed Point Skipped Hops')::int,0)<>skips THEN
   RAISE EXCEPTION 'expected % skipped hops for %: %',skips,q,p;
 END IF;
 FOR r IN EXECUTE q LOOP got:=array_append(got,r.endpoint); END LOOP;
 got:=ARRAY(SELECT x FROM unnest(got) x ORDER BY x);
 IF got IS DISTINCT FROM want THEN
   RAISE EXCEPTION 'wrong % endpoints for %: got %, expected %',mode,q,got,want;
 END IF;
END $$;

DO $$
DECLARE
 q text=$query$SELECT DISTINCT endpoint FROM GRAPH_TABLE(g MATCH (a IS v WHERE a.id=13::bigint)
 -[e1 IS e]->(b IS v)-[e2 IS e]->(c IS v)-[e3 IS e]->(d IS v)
 -[e4 IS e]->(h IS v)-[e5 IS e]->(z IS v) COLUMNS(z.id AS endpoint)) gt$query$;
 other text; six text; expected bigint[]=ARRAY[13,14,15];
 counted text='SELECT count(*) AS endpoint FROM ('||q||') t';
BEGIN
 PERFORM pg_temp.chain_check(q,expected,'auto');
 PERFORM pg_temp.chain_check('/*+ GraphRoute(relational) */ '||q,expected,'ordinary');
 PERFORM pg_temp.chain_check('/*+ GraphRoute(btree) */ '||q,expected,'btree');
 PERFORM pg_temp.chain_check(replace(q,'a.id=13','a.id=1'),ARRAY[3],'auto',0);
 PERFORM pg_temp.chain_check(replace(q,'a.id=13','a.id=24'),ARRAY[24],'auto',3);
 PERFORM pg_temp.chain_check(replace(q,'a.id=13','a.id=4'),ARRAY[11],'auto');
 PERFORM pg_temp.chain_check(replace(q,'a.id=13','a.id=18'),ARRAY[23],'auto');
 six:=replace(q,'(z IS v)','(j IS v)-[e6 IS e]->(z IS v)');
 PERFORM pg_temp.chain_check(replace(six,'a.id=13','a.id=1'),ARRAY[1],'auto');
 PERFORM pg_temp.chain_check(replace(six,'a.id=13','a.id=18'),'{}','auto');
 -- The first four e steps converge, but the last step uses another label.
 other:=replace(q,'e5 IS e','e5 IS f');
 PERFORM pg_temp.chain_check(other,ARRAY[16,17],'fallback');
 PERFORM pg_temp.chain_check('/*+ GraphRoute(btree) */ '||other,ARRAY[16,17],'btree');
 PERFORM pg_temp.chain_check('/*+ GraphRoute(btree) */ '||
                            replace(other,'a.id=13','a.id=24'),ARRAY[17],'btree',0);
 PERFORM pg_temp.chain_check(replace(q,'(c IS v)','(c IS v WHERE c.id=14::bigint)'),
                            ARRAY[14,15],'fallback');
 PERFORM pg_temp.chain_check(replace(q,'a.id=13','a.id<=3'),ARRAY[1,2,3],'fallback');
 PERFORM pg_temp.chain_check(replace(q,'(h IS v)-[e5 IS e]->',''),expected,'fallback');
 -- Without DISTINCT all 1 + 5 + 10 walks (including duplicates) survive.
 PERFORM pg_temp.chain_check(replace(q,'SELECT DISTINCT','SELECT'),
                            ARRAY[13::bigint]||array_fill(14::bigint,ARRAY[5])||
                            array_fill(15::bigint,ARRAY[10]),'fallback');
 -- Only the child DISTINCT may discard path multiplicity.  The wrapper
 -- still counts every distinct endpoint, including through an OFFSET fence.
 PERFORM pg_temp.chain_check(counted,ARRAY[3],'count');
 PERFORM pg_temp.chain_check(replace(counted,') t',' OFFSET 0) t'),ARRAY[3],'count');
 PERFORM pg_temp.chain_check(replace(counted,'a.id=13','a.id=16'),ARRAY[0],'count');
 PERFORM pg_temp.chain_check(replace(counted,'SELECT DISTINCT','SELECT'),ARRAY[16],'no_set');
 PERFORM pg_temp.chain_check(replace(counted,') t',' OFFSET 1) t'),ARRAY[2],'no_set');
 PERFORM pg_temp.chain_check(replace(counted,') t',' LIMIT 1) t'),ARRAY[1],'no_set');
 PERFORM pg_temp.chain_check(replace(counted,'count(*)','count(*) FILTER (WHERE endpoint>13)'),
                            ARRAY[2],'no_set');
 PERFORM pg_temp.chain_check('/*+ GraphRoute(relational) */ '||counted,ARRAY[3],'ordinary');
 PERFORM pg_temp.chain_check('/*+ GraphRoute(btree) */ '||counted,ARRAY[3],'btree');
 -- The endpoint shortcut is independent of the IDP search budget.
 PERFORM set_config('enable_graph_idp','off',true);
 PERFORM pg_temp.chain_check(counted,ARRAY[3],'count');
 PERFORM set_config('enable_graph_idp','on',true);
 PERFORM set_config('enable_graph_btree','off',true);
 PERFORM pg_temp.chain_check(q,expected,'ordinary');
 PERFORM pg_temp.chain_check(counted,ARRAY[3],'ordinary');
 PERFORM set_config('enable_graph_btree','on',true);
 -- A rejected trial must not leave any prefix joinrels in GEQO or DP.
 PERFORM set_config('geqo','on',true);
 PERFORM set_config('geqo_threshold','2',true);
 PERFORM pg_temp.chain_check(other,ARRAY[16,17],'fallback');
 PERFORM set_config('geqo','off',true);
 PERFORM pg_temp.chain_check(q||' ORDER BY endpoint DESC LIMIT 2',ARRAY[14,15],'fallback');
 -- Retain an explicitly requested order even after eliminating DISTINCT.
 PERFORM set_config('enable_hashagg','off',true);
 PERFORM pg_temp.chain_check(replace(counted,') t',' ORDER BY endpoint DESC) t'),ARRAY[3],'count');
 other:='';
 FOR six IN EXECUTE q||' ORDER BY endpoint DESC' LOOP
   other:=other||six||',';
 END LOOP;
 IF other<>'15,14,13,' THEN RAISE EXCEPTION 'lost ordering %', other; END IF;
 PERFORM set_config('enable_hashagg','on',true);
 -- Dense three-hop case. The estimated number of walks exceeds the
 -- vertex population. Top-level uniqueness needs no second Sort/Unique.
 INSERT INTO e SELECT 1000+a.id*24+b.id,a.id,b.id FROM v a CROSS JOIN v b;
 ANALYZE e;
 PERFORM pg_temp.chain_check(replace(q,'(d IS v)-[e4 IS e]->(h IS v)-[e5 IS e]->',''),
                             ARRAY(SELECT generate_series(1,24)::bigint),'auto');
 DELETE FROM e WHERE id>=1000;
 ANALYZE e;
 DROP INDEX e_src;
 PERFORM pg_temp.chain_check(q,expected,'ordinary');
 PERFORM pg_temp.chain_check(counted,ARRAY[3],'ordinary');
END $$;

-- The two equally sized frontiers are disjoint and alternate signs.
-- A consumed bit must not hide a vertex in a later, unrelated frontier.
DROP PROPERTY GRAPH g;
DELETE FROM e;
DROP TABLE v;
-- A full scan can see a dead NULL entry left by the older column definition.
CREATE TABLE v(id bigint UNIQUE);
INSERT INTO v VALUES(NULL);
DELETE FROM v;
ALTER TABLE v ALTER COLUMN id SET NOT NULL;
INSERT INTO v SELECT generate_series(-1300,1300);
INSERT INTO e SELECT i,0,-i FROM generate_series(1,1300) i;
INSERT INTO e SELECT 2000+i,-i,i FROM generate_series(1,1300) i;
INSERT INTO e SELECT 4000+i,i,-i FROM generate_series(1,1300) i;
INSERT INTO e VALUES (6001,-1,1),(6002,-2,9999),(6003,9999,-8);
CREATE INDEX e_src ON e(src) INCLUDE(dst,id);
CREATE PROPERTY GRAPH g VERTEX TABLES(v KEY(id)) EDGE TABLES(
 e KEY(id) SOURCE KEY(src) REFERENCES v(id) DESTINATION KEY(dst) REFERENCES v(id));
ANALYZE v;
VACUUM ANALYZE e;
DO $$
DECLARE
 q text=$query$/*+ GraphRoute(btree) */ SELECT DISTINCT endpoint
 FROM GRAPH_TABLE(g MATCH (a IS v WHERE a.id=0::bigint)
 -[e1 IS e]->(b IS v)-[e2 IS e]->(c IS v)-[e3 IS e]->(d IS v)
 -[e4 IS e]->(h IS v) COLUMNS(h.id AS endpoint)) gt$query$;
 want bigint[]; p jsonb;
BEGIN
 PERFORM set_config('work_mem','64MB',true);
 want:=ARRAY(SELECT generate_series(1,1300)::bigint);
 PERFORM pg_temp.chain_check(q,want,'btree',0);
 EXECUTE 'EXPLAIN (ANALYZE,TIMING OFF,FORMAT JSON) '||q INTO p;
 IF NOT jsonb_path_exists(p,'$.**."Graph Vertex Bitmap Scans" ? (@ > 0)') THEN
   RAISE EXCEPTION 'missing dense graph vertex check: %', p;
 END IF;
 DELETE FROM v WHERE id IN (9,-11);
 want:=ARRAY(SELECT i::bigint FROM generate_series(1,1300) i WHERE i NOT IN (9,11));
 PERFORM pg_temp.chain_check(q,want,'btree',0);
 PERFORM set_config('work_mem','4MB',true);
 PERFORM pg_temp.chain_check(q,want,'btree',0);
 PERFORM set_config('work_mem','64MB',true);
 -- More than 512 distinct key pages. Discard an incomplete bitmap.
 INSERT INTO v SELECT i::bigint << 12 FROM generate_series(10000,10639) i;
 ANALYZE v;
 PERFORM pg_temp.chain_check(q,want,'btree',0);
 EXECUTE 'EXPLAIN (ANALYZE,TIMING OFF,FORMAT JSON) '||q INTO p;
 IF jsonb_path_exists(p,'$.**."Graph Vertex Bitmap Scans" ? (@ > 0)') THEN
   RAISE EXCEPTION 'expected sparse graph fallback: %', p;
 END IF;
END $$;
RESET search_path;
DROP SCHEMA ggc_auto_chain CASCADE;
RESET graph_btree_max_candidates;
RESET enable_graph_btree;
RESET geqo;
RESET jit;
\echo graph long-chain search and exact-hop endpoints: ok
