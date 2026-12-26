\set ECHO none
BEGIN;
SET LOCAL client_min_messages=warning;
SET LOCAL jit=off;
SET LOCAL work_mem='4MB';
SET LOCAL enable_graph_btree=on;
SET LOCAL enable_graph_idp=on;
SET LOCAL graph_btree_max_candidates=8;
-- Isolate ordinary PG costs from the calibrated role in graph_cbo.
CREATE ROLE ggc_meet_role;
CREATE SCHEMA ggc_meet AUTHORIZATION ggc_meet_role;
SET LOCAL ROLE ggc_meet_role;
SET LOCAL search_path=ggc_meet,pg_catalog;
CREATE TABLE v(id bigint PRIMARY KEY);
CREATE TABLE e(id bigint PRIMARY KEY, src bigint NOT NULL, dst bigint NOT NULL);
INSERT INTO v SELECT generate_series(1,320);
-- Exactly 8 outward and inward edges per vertex, including two different
-- edges to the same neighbor. The wraparound permits testing negative offsets.
INSERT INTO e
 SELECT (v.id-1)*8+n,v.id,1+(v.id-1+d)%320
 FROM v CROSS JOIN unnest(ARRAY[1,1,2,3,5,8,13,21]) WITH ORDINALITY u(d,n);
CREATE INDEX e_src ON e(src) INCLUDE(dst,id);
CREATE INDEX e_dst ON e(dst) INCLUDE(src,id);
CREATE PROPERTY GRAPH g VERTEX TABLES(v KEY(id)) EDGE TABLES(e KEY(id)
 SOURCE KEY(src) REFERENCES v(id) DESTINATION KEY(dst) REFERENCES v(id));
CREATE TABLE probe(id int PRIMARY KEY, vertex_id bigint);
INSERT INTO probe VALUES(1,3),(2,3),(3,101),(4,NULL);
ANALYZE v;
ANALYZE e;
ANALYZE probe;

-- Each statement must be planned on its own for hints and PREPARE to be real.
CREATE FUNCTION pg_temp.meet_rows(q text) RETURNS SETOF jsonb LANGUAGE plpgsql AS $$
DECLARE r record;
BEGIN
 FOR r IN EXECUTE q LOOP RETURN NEXT to_jsonb(r); END LOOP;
END $$;

CREATE FUNCTION pg_temp.meet_check(label text, q text, oracle text,
 expected int, need_meet boolean DEFAULT true, need_rescan boolean DEFAULT false,
 min_batches int DEFAULT 1)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE
 p jsonb; node jsonb; got bigint; distinct_got bigint; mismatch boolean;
BEGIN
 EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON,TIMING OFF) '||q INTO p;
 WITH RECURSIVE plans(n) AS (SELECT p->0->'Plan' UNION ALL
   SELECT child FROM plans CROSS JOIN LATERAL jsonb_array_elements(n->'Plans') child)
 SELECT n INTO node FROM plans WHERE n->>'Custom Plan Provider' LIKE 'GraphExpand%'
 ORDER BY (n ? 'Graph Meet Position') DESC LIMIT 1;
 WITH actual AS MATERIALIZED (SELECT * FROM pg_temp.meet_rows(q)),
      wanted AS MATERIALIZED (SELECT * FROM pg_temp.meet_rows(oracle))
 SELECT (SELECT count(*) FROM actual),(SELECT count(DISTINCT a) FROM actual a),
   EXISTS ((TABLE actual EXCEPT ALL TABLE wanted) UNION ALL
           (TABLE wanted EXCEPT ALL TABLE actual))
 INTO got,distinct_got,mismatch;
 IF mismatch OR (expected IS NOT NULL AND expected<>got) THEN
   RAISE EXCEPTION 'bag mismatch on %, % rows expected %, plan %',label,got,expected,p;
 END IF;
 IF label='auto' AND node->>'Graph Direct AUTO Search' IS DISTINCT FROM 'true' THEN
   RAISE EXCEPTION 'expected selective direct AUTO route: %',p;
 END IF;
 IF min_batches>1 AND ((node->>'Graph Left Rescans')::int IS DISTINCT FROM
                       (node->>'Graph Meet Batches')::int-1) THEN
   RAISE EXCEPTION 'incorrect number of batch rescans on %: %',label,p;
 END IF;
 IF need_meet AND (node->>'Graph Search' IS DISTINCT FROM 'IDP' OR
    node->>'Custom Plan Provider'  IS DISTINCT FROM 'GraphExpandFixed' OR
    coalesce((node->>'Graph Meet Position')::int,0) NOT BETWEEN 1 AND 3 OR
    coalesce((node->>'Graph Meet Batches')::int,0)<min_batches) THEN
   RAISE EXCEPTION 'missing graph split or batches on %: %',label,p;
 END IF;
 IF need_rescan AND (coalesce((node->>'Actual Loops')::int,0)<2 OR
                     coalesce((node->>'Graph Rescans')::int,0)<1) THEN
   RAISE EXCEPTION 'graph was not rescanned: %',p;
 END IF;
 IF label IN ('key batches','missing meet vertex') AND
    (node->>'Graph Meet Key Only' IS DISTINCT FROM 'true' OR
     (node->>'Graph Meet Vertex Checks')::int IS DISTINCT FROM
     (node->>'Graph Meet Batches')::int) THEN
   RAISE EXCEPTION 'expected one shared vertex check per batch on %: %',label,p;
 END IF;
 IF label='out' AND distinct_got<>56 THEN
   RAISE EXCEPTION 'expected 56 distinct projected rows among 116 walks, got %',distinct_got;
 END IF;
END $$;

DO $$
DECLARE
 prefix text:='/*+ GraphRoute(btree) */ ';
 graph text:=$q$GRAPH_TABLE(g MATCH (a IS v WHERE a.id=1::bigint)
  -[x IS e]->(b IS v)-[y IS e]->(c IS v)-[z IS e]->(d IS v)
  -[w IS e]->(f IS v WHERE f.id=18::bigint)
  COLUMNS(a.id AS origin,b.id AS b,c.id AS middle,d.id AS d,f.id AS endpoint)) gt$q$;
 oracle text:=$q$SELECT a.id AS origin,b.id AS b,c.id AS middle,d.id AS d,f.id AS endpoint
  FROM v a JOIN e x ON x.src=a.id JOIN v b ON b.id=x.dst
  JOIN e y ON y.src=b.id JOIN v c ON c.id=y.dst
  JOIN e z ON z.src=c.id JOIN v d ON d.id=z.dst
  JOIN e w ON w.src=d.id JOIN v f ON f.id=w.dst
  WHERE a.id=1::bigint AND f.id=18::bigint$q$;
 q text; sql_join text; extra_cols text:=',x.id AS x,y.id AS y,z.id AS z,w.id AS w,y.src AS ys,w.dst AS wd';
 mode text; dest integer;
BEGIN
 -- 116 walks for a displacement of 17. Some projected rows repeat.
 PERFORM pg_temp.meet_check('out',prefix||'SELECT * FROM '||graph,oracle,116);
 PERFORM pg_temp.meet_check('auto','SELECT * FROM '||graph,oracle,116,true);
 PERFORM pg_temp.meet_check('relational','/*+ GraphRoute(relational) */ SELECT * FROM '||graph,oracle,116,false);
 q:='SELECT * FROM '||replace(graph,' AS endpoint',' AS endpoint'||extra_cols);
 sql_join:=replace(oracle,' AS endpoint',' AS endpoint'||extra_cols);
 PERFORM pg_temp.meet_check('physical edge IDs',prefix||q,sql_join,116);
 -- A key on an interior vertex or edge cannot be treated as an anchor
 -- filter. Without either predicate the result would contain 116 rows.
 PERFORM pg_temp.meet_check('interior vertex',
   prefix||replace(q,'(c IS v)','(c IS v WHERE c.id>=8::bigint)'),
   sql_join||' AND c.id>=8',72,false);
 PERFORM pg_temp.meet_check('interior edge',
   prefix||replace(q,'[z IS e]','[z IS e WHERE z.dst<15::bigint]'),
   sql_join||' AND z.dst<15',46,false);
 -- The reverse half must reconstruct edge IDs and stored src/dst exactly.
 q:=replace(replace(replace(q,'-[y IS e]->','<-[y IS e]-'),'-[w IS e]->','<-[w IS e]-'),'f.id=18','f.id=5');
 sql_join:=replace(replace(replace(sql_join,'y.src=b.id JOIN v c ON c.id=y.dst',
          'y.dst=b.id JOIN v c ON c.id=y.src'),'w.src=d.id JOIN v f ON f.id=w.dst',
          'w.dst=d.id JOIN v f ON f.id=w.src'),'f.id=18','f.id=5');
 PERFORM pg_temp.meet_check('mixed directions',prefix||q,sql_join,117);
 PERFORM pg_temp.meet_check('no walks',prefix||'SELECT * FROM '||replace(graph,'f.id=18','f.id=250'),
   replace(oracle,'f.id=18','f.id=250'),0,false);
 PERFORM pg_temp.meet_check('absent anchor',prefix||'SELECT * FROM '||replace(graph,'f.id=18','f.id=500'),
   replace(oracle,'f.id=18','f.id=500'),0,false);
 -- Repeated physical plans with different keys and a return to the old key.
 q:=replace(replace(graph,'a.id=1::bigint','a.id=$1'),'f.id=18::bigint','f.id=$2');
 EXECUTE 'PREPARE meet_plan(bigint,bigint) AS '||prefix||'SELECT * FROM '||q;
 FOREACH mode IN ARRAY ARRAY['force_custom_plan','force_generic_plan'] LOOP
   PERFORM set_config('plan_cache_mode',mode,true);
   FOREACH dest IN ARRAY ARRAY[18,5,250,18] LOOP
     PERFORM pg_temp.meet_check(mode||' to '||dest,format('EXECUTE meet_plan(1,%s)',dest),
       replace(oracle,'f.id=18','f.id='||dest),CASE dest WHEN 18 THEN 116 WHEN 5 THEN 16 ELSE 0 END,
       mode='force_custom_plan' AND dest=18);
   END LOOP;
 END LOOP;
 DEALLOCATE meet_plan;
 PERFORM set_config('plan_cache_mode','auto',true);
 -- The graph must actually rescan. Re-reading a materialized result is insufficient.
 PERFORM set_config('enable_material','off',true);
 PERFORM set_config('enable_memoize','off',true);
 PERFORM set_config('enable_nestloop','on',true);
 PERFORM set_config('enable_hashjoin','off',true);
 PERFORM set_config('enable_mergejoin','off',true);
 q:='SELECT t.id,gt.* FROM probe t LEFT JOIN '||graph||' ON t.vertex_id=gt.middle';
 sql_join:='SELECT t.id,gt.* FROM probe t LEFT JOIN ('||oracle||') gt ON t.vertex_id=gt.middle';
 PERFORM pg_temp.meet_check('nested-loop rescans',prefix||q,sql_join,18,true,true);
END $$;

-- The right half has 8 * 8 * 27 bindings for the same join key. Keep
-- its two materialized frontiers small. Only the streaming last step
-- should exceed the meet hash budget, not the Fixed frontier budget.
-- A left half from 1 reaches 64 only via three displacements of 21. Every
-- right binding must therefore appear exactly once, including the last batch.
SET LOCAL enable_hashjoin=on;
SET LOCAL enable_mergejoin=on;
SET LOCAL enable_material=on;
SET LOCAL enable_memoize=on;
CREATE TABLE f(id bigint PRIMARY KEY, src bigint NOT NULL, dst bigint NOT NULL);
INSERT INTO f
 SELECT (id-1)*27+n,id,1+id%320 FROM v CROSS JOIN
 generate_series(1,CASE WHEN id=64 THEN 27 WHEN id IN (65,66) THEN 8 ELSE 12 END) n;
CREATE INDEX f_src ON f(src) INCLUDE(dst,id);
CREATE INDEX f_dst ON f(dst) INCLUDE(src,id);
CREATE PROPERTY GRAPH multifan VERTEX TABLES(v KEY(id)) EDGE TABLES(
 e KEY(id) SOURCE KEY(src) REFERENCES v(id) DESTINATION KEY(dst) REFERENCES v(id),
 f KEY(id) SOURCE KEY(src) REFERENCES v(id) DESTINATION KEY(dst) REFERENCES v(id));
ANALYZE f;
PREPARE meet_batches AS /*+ GraphRoute(btree) */
 SELECT * FROM GRAPH_TABLE(multifan MATCH (a IS v WHERE a.id=1::bigint)
  -[x IS e]->(b IS v)-[y IS e]->(c IS v)-[z IS e]->(d IS v)
  -[r IS f]->(h IS v)-[s IS f]->(i IS v)-[t IS f]->(j IS v WHERE j.id=67::bigint)
  COLUMNS(d.id AS middle,r.id AS first_edge,s.id AS second_edge,t.id AS third_edge)) gt;
DO $$
DECLARE plan jsonb;
BEGIN
 -- Cache the plan at 4 MB. Execution must honor the smaller current limit.
 EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE meet_batches' INTO plan;
 PERFORM set_config('work_mem','64kB',true);
 PERFORM pg_temp.meet_check('multiple batches','EXECUTE meet_batches',
  $q$WITH l AS MATERIALIZED (
     SELECT d.id FROM v a JOIN e x ON x.src=a.id JOIN v b ON b.id=x.dst
     JOIN e y ON y.src=b.id JOIN v c ON c.id=y.dst
     JOIN e z ON z.src=c.id JOIN v d ON d.id=z.dst WHERE a.id=1),
   rhs AS MATERIALIZED (
     SELECT r.src,r.id AS first_edge,s.id AS second_edge,t.id AS third_edge
     FROM v j JOIN f t ON t.dst=j.id JOIN v i ON i.id=t.src
     JOIN f s ON s.dst=i.id JOIN v h ON h.id=s.src
     JOIN f r ON r.dst=h.id WHERE j.id=67)
   SELECT l.id AS middle,first_edge,second_edge,third_edge
   FROM l JOIN rhs ON rhs.src=l.id$q$,1728,true,false,2);
END $$;
DEALLOCATE meet_batches;
SET LOCAL work_mem='4MB';

-- The two halves meet only at vertex 64. Double the parallel right
-- edges so even compact key records must span more than one 64kB batch.
SAVEPOINT test_meet_keys;
INSERT INTO f SELECT id+100000,src,dst FROM f WHERE src=64;
PREPARE meet_keys AS /*+ GraphRoute(btree) */
 SELECT * FROM GRAPH_TABLE(multifan MATCH (a IS v WHERE a.id=1::bigint)
  -[x IS e]->(b IS v)-[y IS e]->(c IS v)-[z IS e]->(d IS v)
  -[r IS f]->(h IS v)-[s IS f]->(i IS v)-[t IS f]->(j IS v WHERE j.id=67::bigint)
  COLUMNS(d.id AS middle)) gt;
DO $$
DECLARE plan jsonb;
BEGIN
 EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE meet_keys' INTO plan;
 PERFORM set_config('work_mem','64kB',true);
 PERFORM pg_temp.meet_check('key batches','EXECUTE meet_keys',
  'SELECT 64::bigint AS middle FROM generate_series(1,3456)',3456,true,false,2);
 -- Both halves still contain this edge key, but a missing vertex must
 -- eliminate every walk, even when reusing the same prepared statement.
 DELETE FROM v WHERE id=64;
 PERFORM pg_temp.meet_check('missing meet vertex','EXECUTE meet_keys',
  'SELECT 64::bigint AS middle WHERE false',0,true,false,2);
END $$;
DEALLOCATE meet_keys;
ROLLBACK TO test_meet_keys;
RELEASE test_meet_keys;

-- A large memory budget alone cannot justify skipping ordinary joins.
-- Each side has too many estimated edge visits. Only plan this pattern.
DO $$
DECLARE
 q text:='SELECT * FROM GRAPH_TABLE(multifan MATCH (a IS v WHERE a.id=1::bigint)';
 p jsonb;
BEGIN
 FOR i IN 1..9 LOOP
   q:=q||format('-[e%s IS f]->(b%s IS v%s)',i,i,
     CASE WHEN i=9 THEN ' WHERE b9.id=12::bigint' ELSE '' END);
 END LOOP;
 PERFORM set_config('work_mem','128MB',true);
 EXECUTE 'EXPLAIN (FORMAT JSON) '||q||' COLUMNS(b4.id AS middle)) gt' INTO p;
 IF p::text LIKE '%"Graph Direct AUTO Search": true%' THEN
   RAISE EXCEPTION 'dense traversal skipped relational comparison: %',p;
 END IF;
 PERFORM set_config('work_mem','4MB',true);
END $$;

-- More possible starting points than physical-candidate slots. Both end
-- orders must remain available even if a whole one-sided walk ranks poorly.
CREATE TABLE chain_v(id bigint PRIMARY KEY);
CREATE TABLE chain_e(id bigint PRIMARY KEY, src bigint NOT NULL, dst bigint NOT NULL);
INSERT INTO chain_v SELECT generate_series(-2,4);
INSERT INTO chain_e VALUES
 (101,-2,-1),(102,-1,0),(103,0,0),(104,0,1),(105,0,1),
 (106,1,2),(107,2,0),(108,2,3),(109,3,1),(110,3,6);
CREATE INDEX chain_src ON chain_e(src) INCLUDE(id,dst);
CREATE INDEX chain_dst ON chain_e(dst) INCLUDE(id,src);
CREATE PROPERTY GRAPH chain_g VERTEX TABLES(chain_v KEY(id))
 EDGE TABLES(chain_e KEY(id) SOURCE KEY(src) REFERENCES chain_v(id)
             DESTINATION KEY(dst) REFERENCES chain_v(id));
ANALYZE chain_v;
ANALYZE chain_e;
DO $$
DECLARE
 q text:='SELECT * FROM GRAPH_TABLE(chain_g MATCH (a IS chain_v WHERE a.id=-2::bigint)';
 p jsonb; node jsonb; n bigint;
BEGIN
 FOR i IN 1..20 LOOP
   q:=q||format('-[e%s IS chain_e]->(b%s IS chain_v%s)',i,i,
     CASE WHEN i=20 THEN ' WHERE b20.id=0::bigint' ELSE '' END);
 END LOOP;
 q:=q||' COLUMNS(a.id AS first_key,b20.id AS last_key)) gt';
 -- Count the same walks independently of join search and graph execution.
 WITH RECURSIVE walks(k,v) AS (
    SELECT 0,-2::bigint UNION ALL
    SELECT w.k+1,t.id FROM walks w JOIN chain_e e ON w.v=e.src
    JOIN chain_v t ON t.id=e.dst WHERE w.k<20)
 SELECT count(*) INTO n FROM walks WHERE k=20 AND v=0;
 EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) '||q INTO p;
 node:=p->0->'Plan';
 IF n<>14015 OR (node->>'Actual Rows')::numeric::bigint IS DISTINCT FROM n OR
    node->>'Graph Direct AUTO Search' IS DISTINCT FROM 'true' OR
    coalesce((node->>'Graph IDP Rounds')::int,0)<2 OR
    coalesce((node->>'Graph Meet Position')::int,0) NOT BETWEEN 1 AND 19 OR
    coalesce((node->>'Graph Plan Candidates')::int,0) NOT BETWEEN 1 AND 8 THEN
   RAISE EXCEPTION 'long dual-anchor path: % %',n,p;
 END IF;
END $$;
ROLLBACK;
\echo graph dual-anchor execution and bounded hash batches: ok
