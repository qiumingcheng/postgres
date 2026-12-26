\set ECHO none
SET client_min_messages=warning;
SET jit=off;
SET enable_graph_btree=on;
SET enable_graph_idp=on;
SET graph_btree_max_candidates=8;
SET graph_idp_max_states=32768;
CREATE SCHEMA ggc_idp;
SET search_path=ggc_idp,public;
CREATE TABLE v(id bigint PRIMARY KEY, name text);
CREATE TABLE e(id bigint PRIMARY KEY, src bigint NOT NULL, dst bigint NOT NULL,
               weight integer);
INSERT INTO v SELECT i,'node-'||i FROM generate_series(1,7) i;
INSERT INTO e VALUES
 (1,1,2,7),(2,1,2,NULL),(3,1,3,8),(4,2,3,1),(5,3,1,2),
 (6,2,2,3),(7,3,4,4),(8,4,2,6),(9,4,5,4),(10,5,6,1),
 (11,6,4,9),(12,5,99,5),(13,99,5,2);
CREATE INDEX e_out ON e(src) INCLUDE(dst,id);
CREATE INDEX e_in ON e(dst) INCLUDE(src,id);
CREATE PROPERTY GRAPH g VERTEX TABLES(v KEY(id)) EDGE TABLES(e KEY(id)
 SOURCE KEY(src) REFERENCES v(id) DESTINATION KEY(dst) REFERENCES v(id));
ANALYZE v;
ANALYZE e;

-- Keep route hints on separate, top-level statements.  Do not use an EXCEPT
-- wrapper to plan two graph regions together, or silently ignore duplicates.
CREATE FUNCTION pg_temp.idp_rows(q text) RETURNS SETOF jsonb LANGUAGE plpgsql AS $$
DECLARE r record;
BEGIN
 FOR r IN EXECUTE q LOOP RETURN NEXT to_jsonb(r); END LOOP;
END $$;

CREATE FUNCTION pg_temp.idp_check(q text, oracle text, mode text DEFAULT 'fixed')
RETURNS void LANGUAGE plpgsql AS $$
DECLARE p jsonb; node jsonb; actual text; route text;
        reference text:=oracle;
BEGIN
 FOREACH route IN ARRAY ARRAY['relational','btree','auto'] LOOP
   actual:=CASE WHEN route='auto' THEN q ELSE format('/*+ GraphRoute(%s) */ ',route)||q END;
   EXECUTE 'EXPLAIN (FORMAT JSON) '||actual INTO p;
   WITH RECURSIVE plans(n) AS (SELECT p->0->'Plan' UNION ALL
     SELECT child FROM plans CROSS JOIN LATERAL jsonb_array_elements(n->'Plans') child)
   SELECT n INTO node FROM plans WHERE n->>'Custom Plan Provider'='GraphExpandFixed';
   IF (route='relational' OR mode='no_index') AND node IS NOT NULL THEN
     RAISE EXCEPTION 'unexpected fixed route (%): %',route,p;
   END IF;
   IF route='btree' AND mode<>'no_index' AND node IS NULL THEN
     RAISE EXCEPTION 'missing fixed route: %',p;
   END IF;
   IF route='btree' AND mode='idp' AND
      (node->>'Graph Search' IS DISTINCT FROM 'IDP' OR
       coalesce((node->>'Graph IDP Transitions')::int,0) NOT BETWEEN 1 AND current_setting('graph_idp_max_states')::int OR
       coalesce((node->>'Graph IDP States')::int,0)<1 OR
       coalesce((node->>'Graph IDP Rounds')::int,0)<1 OR
       coalesce((node->>'Graph Plan Candidates')::int,0) NOT BETWEEN 1 AND current_setting('graph_btree_max_candidates')::int) THEN
     RAISE EXCEPTION 'invalid IDP search diagnostics: %',p;
   END IF;
   IF NOT current_setting('enable_graph_idp')::boolean AND node->>'Graph Search'='IDP' THEN
     RAISE EXCEPTION 'IDP active while disabled: %',p;
   END IF;
   IF EXISTS (
     WITH got AS MATERIALIZED (SELECT * FROM pg_temp.idp_rows(actual)),
          want AS MATERIALIZED (SELECT * FROM pg_temp.idp_rows(reference))
     (TABLE got EXCEPT ALL TABLE want) UNION ALL
     (TABLE want EXCEPT ALL TABLE got)
   ) THEN
     RAISE EXCEPTION 'graph bag mismatch on %: %',route,q;
   END IF;
   -- First validate the rewrite against hand-written joins. Compare both
   -- graph routes directly to the validated relational plan thereafter.
   IF route='relational' THEN reference:=actual; END IF;
 END LOOP;
END $$;

DO $$
DECLARE
 star text=$q$SELECT * FROM GRAPH_TABLE(g MATCH
   (a IS v)-[x IS e]->(b IS v), (a)-[y IS e]->(c IS v), (a)-[z IS e]->(d IS v)
   COLUMNS(a.id AS origin,b.id AS b,c.id AS c,d.id AS d)) gt$q$;
 star_sql text=$q$SELECT a.id AS origin,b.id AS b,c.id AS c,d.id AS d
   FROM v a JOIN e x ON x.src=a.id JOIN v b ON b.id=x.dst
   JOIN e y ON y.src=a.id JOIN v c ON c.id=y.dst
   JOIN e z ON z.src=a.id JOIN v d ON d.id=z.dst$q$;
BEGIN
 -- Parallel edges map to identical projected rows. The common vertex is
 -- bound once, and distinct edge variables may use the same edge in a WALK.
 PERFORM pg_temp.idp_check(star,star_sql,'idp');
 -- Neither of the first two paths connects to the other until path three.
 PERFORM pg_temp.idp_check($q$SELECT * FROM GRAPH_TABLE(g MATCH
   (a IS v)-[x IS e]->(b IS v), (c IS v)-[z IS e]->(d IS v), (b)-[y IS e]->(c)
   WHERE b.id<>d.id AND y.weight<x.weight
   COLUMNS(a.name AS origin,x.id AS first_id,y.weight AS w,z.dst AS last_id)) gt$q$,
   $q$SELECT a.name AS origin,x.id AS first_id,y.weight AS w,z.dst AS last_id
   FROM v a JOIN e x ON x.src=a.id JOIN v b ON b.id=x.dst
   JOIN e y ON y.src=b.id JOIN v c ON c.id=y.dst
   JOIN e z ON z.src=c.id JOIN v d ON d.id=z.dst
   WHERE b.id<>d.id AND y.weight<x.weight$q$,'idp');
 -- Close a cycle on its first vertex, then branch from an earlier vertex.
 PERFORM pg_temp.idp_check($q$SELECT * FROM GRAPH_TABLE(g MATCH
   (a IS v)-[x IS e]->(b IS v)-[y IS e]->(c IS v)-[z IS e]->(a),
   (b)<-[r IS e]-(d IS v)
   COLUMNS(a.id AS a,b.id AS b,c.id AS c,d.name AS d,x.id AS x,r.weight AS w)) gt$q$,
   $q$SELECT a.id AS a,b.id AS b,c.id AS c,d.name AS d,x.id AS x,r.weight AS w
   FROM v a JOIN e x ON x.src=a.id JOIN v b ON b.id=x.dst
   JOIN e y ON y.src=b.id JOIN v c ON c.id=y.dst
   JOIN e z ON z.src=c.id AND z.dst=a.id
   JOIN e r ON r.dst=b.id JOIN v d ON d.id=r.src$q$,'idp');
 -- Both filters on a repeated vertex apply. Preserve physical src/dst of
 -- an undirected edge, and count an undirected self-loop only once.
 PERFORM pg_temp.idp_check($q$SELECT * FROM GRAPH_TABLE(g MATCH
   (a IS v WHERE a.id>=2::bigint)-[x IS e]-(b IS v),
   (a WHERE a.id<4::bigint)<-[y IS e]-(c IS v)
   COLUMNS(a.name AS origin,b.id AS b,c.id AS c,x.src AS xs,x.dst AS xd,y.weight AS w)) gt$q$,
   $q$SELECT a.name AS origin,b.id AS b,c.id AS c,x.src AS xs,x.dst AS xd,y.weight AS w
   FROM v a JOIN e x ON true JOIN v b ON (x.src=a.id AND x.dst=b.id) OR (x.dst=a.id AND x.src=b.id)
   JOIN e y ON y.dst=a.id JOIN v c ON c.id=y.src WHERE a.id>=2 AND a.id<4$q$);
 -- End-point DISTINCT must not turn a branch into a linear traversal.
 PERFORM pg_temp.idp_check($q$SELECT DISTINCT endpoint FROM GRAPH_TABLE(g MATCH
   (a IS v WHERE a.id=1::bigint)-[x IS e]->(b IS v),
   (a)-[y IS e]->(c IS v)-[z IS e]->(d IS v) COLUMNS(d.id AS endpoint)) gt$q$,
   $q$SELECT DISTINCT d.id AS endpoint FROM v a
   JOIN e x ON x.src=a.id JOIN v b ON b.id=x.dst
   JOIN e y ON y.src=a.id JOIN v c ON c.id=y.dst
   JOIN e z ON z.src=c.id JOIN v d ON d.id=z.dst WHERE a.id=1$q$);
 PERFORM set_config('graph_idp_max_states','64',true);
 PERFORM pg_temp.idp_check(star,star_sql,'idp');
END $$;

-- Nine spokes exceed one DP round. Avoid invoking the relational planner
-- on 19 relations here. Vertex 5 has exactly one visible neighbor (6), so
-- the WALK has one solution even though edge 12 also starts at vertex 5.
DO $$
DECLARE
 q text:='/*+ GraphRoute(btree) */ SELECT * FROM GRAPH_TABLE(g MATCH ';
 p jsonb; node jsonb; rows_seen jsonb[];
BEGIN
 FOR i IN 1..9 LOOP
   q:=q||CASE WHEN i=1 THEN '(a IS v WHERE a.id=5::bigint)' ELSE ', (a)' END||
      format('-[x%s IS e]->(b%s IS v)',i,i);
 END LOOP;
 q:=q||' COLUMNS(a.id AS origin,b1.id AS first_dst,b9.id AS last_dst)) gt';
 EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
 WITH RECURSIVE plans(n) AS (SELECT p->0->'Plan' UNION ALL
   SELECT child FROM plans CROSS JOIN LATERAL jsonb_array_elements(n->'Plans') child)
 SELECT n INTO node FROM plans WHERE n->>'Custom Plan Provider'='GraphExpandFixed';
 IF node->>'Graph Search' IS DISTINCT FROM 'IDP' OR
    coalesce((node->>'Graph IDP Rounds')::int,0)<2 OR
    coalesce((node->>'Graph IDP Transitions')::int,0) NOT BETWEEN 1 AND current_setting('graph_idp_max_states')::int THEN
   RAISE EXCEPTION 'missing bounded multi-round search: %',p;
 END IF;
 rows_seen:=ARRAY(SELECT * FROM pg_temp.idp_rows(q));
 IF rows_seen IS DISTINCT FROM ARRAY['{"origin":5,"first_dst":6,"last_dst":6}'::jsonb] THEN
   RAISE EXCEPTION 'incomplete or duplicate nine-spoke result: %',rows_seen;
 END IF;
END $$;

DO $$
DECLARE
 q text=$q$SELECT * FROM GRAPH_TABLE(g MATCH
   (a IS v WHERE a.id=1::bigint)-[x IS e]->(b IS v)-[y IS e]->(c IS v)
   -[z IS e]->(d IS v WHERE d.id=4::bigint)
   COLUMNS(a.id AS a,b.id AS b,c.id AS c,d.id AS d,x.weight AS w,z.id AS last_id)) gt$q$;
 oracle text=$q$SELECT a.id AS a,b.id AS b,c.id AS c,d.id AS d,x.weight AS w,z.id AS last_id
   FROM v a JOIN e x ON x.src=a.id JOIN v b ON b.id=x.dst
   JOIN e y ON y.src=b.id JOIN v c ON c.id=y.dst
   JOIN e z ON z.src=c.id JOIN v d ON d.id=z.dst WHERE a.id=1 AND d.id=4$q$;
BEGIN
 PERFORM pg_temp.idp_check(q,oracle);
 PERFORM set_config('enable_graph_idp','off',true);
 PERFORM pg_temp.idp_check(q,oracle);
 PERFORM set_config('enable_graph_idp','on',true);
 DROP INDEX e_in, e_out;
 PERFORM pg_temp.idp_check(q,oracle,'no_index');
END $$;
RESET search_path;
DROP SCHEMA ggc_idp CASCADE;
RESET graph_btree_max_candidates;
RESET graph_idp_max_states;
RESET enable_graph_idp;
RESET enable_graph_btree;
RESET jit;
RESET client_min_messages;
\echo graph IDP routing and fixed-hop bags: ok
