\set ECHO none
BEGIN;
SET LOCAL client_min_messages=warning;
SET LOCAL jit=off;
SET LOCAL enable_graph_btree=on;
CREATE SCHEMA ggc_quant;
SET LOCAL search_path=ggc_quant,pg_catalog;
CREATE TABLE v(id bigint PRIMARY KEY, name text);
CREATE TABLE e(id bigint PRIMARY KEY, src bigint NOT NULL, dst bigint NOT NULL, weight int);
CREATE TABLE f(LIKE e INCLUDING ALL);
INSERT INTO v SELECT i,'name-'||i FROM generate_series(1,5) i;
INSERT INTO e VALUES (1,1,2,7),(2,1,2,8),(3,2,3,3),(4,3,1,5),
                     (5,2,2,4),(6,3,4,2),(7,1,99,3),(8,99,4,0);
INSERT INTO f VALUES (11,1,3,6),(12,2,3,4),(13,3,2,8),(14,4,1,9);
CREATE INDEX e_src ON e(src) INCLUDE(dst,id);
CREATE INDEX e_dst ON e(dst) INCLUDE(src,id);
CREATE INDEX f_src ON f(src) INCLUDE(dst,id);
CREATE INDEX f_dst ON f(dst) INCLUDE(src,id);
CREATE PROPERTY GRAPH g VERTEX TABLES(v KEY(id)) EDGE TABLES(
 e KEY(id) SOURCE KEY(src) REFERENCES v(id) DESTINATION KEY(dst) REFERENCES v(id),
 f KEY(id) SOURCE KEY(src) REFERENCES v(id) DESTINATION KEY(dst) REFERENCES v(id));

CREATE FUNCTION pg_temp.quant_rows(q text) RETURNS SETOF jsonb LANGUAGE plpgsql AS $$
DECLARE r record;
BEGIN
 FOR r IN EXECUTE q LOOP RETURN NEXT to_jsonb(r); END LOOP;
END $$;

CREATE FUNCTION pg_temp.quant_check(q text, oracle text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE prefix text;
BEGIN
 FOREACH prefix IN ARRAY ARRAY['/*+ GraphRoute(relational) */ ',
                                '/*+ GraphRoute(btree) */ ',''] LOOP
   IF EXISTS (
     WITH got AS MATERIALIZED (SELECT * FROM pg_temp.quant_rows(prefix||q)),
          want AS MATERIALIZED (SELECT * FROM pg_temp.quant_rows(oracle))
     (TABLE got EXCEPT ALL TABLE want) UNION ALL
     (TABLE want EXCEPT ALL TABLE got)
   ) THEN
     RAISE EXCEPTION 'quantified path multiplicity differs for %',prefix||q;
   END IF;
 END LOOP;
END $$;

-- The two edges from 1 to 2 produce the same projected row. Distinct edge
-- labels may interleave at every hop. BOTH must not double the self-loop.
DO $$
DECLARE arrow text; arcs text; q text; oracle text;
BEGIN
 FOR arrow,arcs IN VALUES
  ('-[IS e|f]->','SELECT src,dst FROM edges'),
  ('<-[IS e|f]-','SELECT dst,src FROM edges'),
  ('-[IS e|f]-','SELECT src,dst FROM edges UNION ALL SELECT dst,src FROM edges WHERE src<>dst')
 LOOP
   q:=format($q$SELECT * FROM GRAPH_TABLE(g MATCH (a IS v WHERE a.id=1::bigint)
      %s{1,3}(b IS v WHERE b.id<=4::bigint) WHERE a.id<>b.id
      COLUMNS(a.name AS origin,b.id AS endpoint)) gt$q$,arrow);
   oracle:=format($q$WITH RECURSIVE edges AS (
       SELECT src,dst FROM e UNION ALL SELECT src,dst FROM f
     ), arcs(x,y) AS (%s), walks(origin,endpoint,depth) AS (
       SELECT name,id,0 FROM v WHERE id=1 UNION ALL
       SELECT w.origin,v.id,w.depth+1 FROM walks w
       JOIN arcs ON arcs.x=w.endpoint JOIN v ON v.id=arcs.y WHERE w.depth<3)
     SELECT origin,endpoint FROM walks WHERE depth>=1 AND endpoint<>1 AND endpoint<=4$q$,arcs);
   PERFORM pg_temp.quant_check(q,oracle);
 END LOOP;
END $$;

-- Fixed bindings on both sides retain their predicates and projections.
-- Repeating the same vertex closes a WALK. A quoted alias must not collide
-- with any synthetic name for an anonymous intermediate vertex.
DO $$ BEGIN
 PERFORM pg_temp.quant_check($q$SELECT * FROM GRAPH_TABLE(g MATCH
   (a IS v)-[x IS e WHERE x.weight>=7]->(b IS v)-[IS f]->{2}(c IS v)
   <-[z IS e]-(d IS v) WHERE x.weight>z.weight
   COLUMNS(a.name AS an,b.id AS b,c.id AS c,d.id AS d,x.id AS x,z.id AS z)) gt$q$,
   $q$SELECT a.name AS an,b.id AS b,c.id AS c,d.id AS d,x.id AS x,z.id AS z
   FROM v a JOIN e x ON x.src=a.id JOIN v b ON b.id=x.dst
   JOIN f p ON p.src=b.id JOIN v m ON m.id=p.dst
   JOIN f r ON r.src=m.id JOIN v c ON c.id=r.dst
   JOIN e z ON z.dst=c.id JOIN v d ON d.id=z.src
   WHERE x.weight>=7 AND x.weight>z.weight$q$);
 PERFORM pg_temp.quant_check($q$SELECT * FROM GRAPH_TABLE(g MATCH
    ("v1" IS v)-[IS e]->{2}("v1") COLUMNS("v1".id AS id)) gt$q$,
    $q$SELECT a.id FROM v a JOIN e x ON x.src=a.id JOIN v b ON b.id=x.dst
       JOIN e y ON y.src=b.id AND y.dst=a.id$q$);
 -- Enumerate the product of two independent length choices. Keep the
 -- binding of the common vertex shared across the two arms.
 PERFORM pg_temp.quant_check($q$SELECT * FROM GRAPH_TABLE(g MATCH
    (a IS v)-[IS e]->{1,2}(b IS v),(a)-[IS f]->{1,2}(c IS v)
    COLUMNS(a.id AS a,b.id AS b,c.id AS c)) gt$q$,
    $q$WITH lhs AS (
        SELECT src,dst FROM e UNION ALL
        SELECT x.src,y.dst FROM e x JOIN v m ON m.id=x.dst JOIN e y ON y.src=m.id),
      rhs AS (
        SELECT src,dst FROM f UNION ALL
        SELECT x.src,y.dst FROM f x JOIN v m ON m.id=x.dst JOIN f y ON y.src=m.id)
    SELECT a.id AS a,b.id AS b,c.id AS c FROM v a
    JOIN lhs ON lhs.src=a.id JOIN v b ON b.id=lhs.dst
    JOIN rhs ON rhs.src=a.id JOIN v c ON c.id=rhs.dst$q$);
END $$;

-- A length-one match is impossible for these endpoint labels. Length two
-- must use w, even though v contains some of the same numeric identities.
CREATE TABLE w(LIKE v INCLUDING ALL);
INSERT INTO w SELECT * FROM v WHERE id=3;
CREATE PROPERTY GRAPH crossg VERTEX TABLES(v KEY(id),w KEY(id)) EDGE TABLES(
 e KEY(id) SOURCE KEY(src) REFERENCES v(id) DESTINATION KEY(dst) REFERENCES w(id) LABEL bridge,
 f KEY(id) SOURCE KEY(src) REFERENCES w(id) DESTINATION KEY(dst) REFERENCES v(id) LABEL bridge);
DO $$ BEGIN
 PERFORM pg_temp.quant_check($q$SELECT * FROM GRAPH_TABLE(crossg MATCH
   (a IS v)-[IS bridge]->{1,2}(b IS v) COLUMNS(a.id AS a,b.id AS b)) gt$q$,
   $q$SELECT a.id AS a,b.id AS b FROM v a JOIN e x ON x.src=a.id
      JOIN w m ON m.id=x.dst JOIN f y ON y.src=m.id JOIN v b ON b.id=y.dst$q$);
END $$;

-- The view definition must retain the parsed quantifier, not one expanded arm.
CREATE VIEW quant_view AS SELECT * FROM GRAPH_TABLE(g MATCH
 (a IS v)-[IS e]->{1,3}(b IS v) COLUMNS(a.id AS first_id,b.id AS last_id)) gt;
DO $$
DECLARE definition text:=pg_get_viewdef('quant_view'::regclass);
BEGIN
 IF position('{1,3}' in definition)=0 THEN RAISE EXCEPTION 'lost quantifier: %',definition; END IF;
 EXECUTE 'CREATE VIEW quant_copy AS '||definition;
 IF EXISTS ((TABLE quant_view EXCEPT ALL TABLE quant_copy) UNION ALL
            (TABLE quant_copy EXCEPT ALL TABLE quant_view)) THEN
   RAISE EXCEPTION 'deparsed graph changed the result';
 END IF;
END $$;

-- Unsupported shapes must not silently become a single ordinary edge.
DO $$
DECLARE pattern text; state text; code text;
BEGIN
 FOR pattern,state IN VALUES
   ('(a IS v)->{1,2}(b IS v)','0A000'),
   ('(a IS v){1,2}-[IS e]->(b IS v)','0A000'),
   ('(a IS v)-[x IS e]->{1,2}(b IS v)','0A000'),
   ('(a IS v)-[IS e WHERE true]->{2}(b IS v)','0A000'),
   ('(a IS v)-[IS e]->{0,2}(b IS v)','0A000'),
   ('(a IS v)-[IS e]->{3,2}(b IS v)','22023'),
   ('(a IS v)-[IS e]->{1,2147483647}(b IS v)','54000'),
   ('(a IS v)-[IS e]->{1,8}(m IS v)-[IS e]->{1,8}(b IS v)','54000'),
   ('(a IS v)-[IS e|f]->{8}(b IS v)','54000')
 LOOP
   code:=NULL;
   BEGIN
     EXECUTE 'EXPLAIN SELECT * FROM GRAPH_TABLE(g MATCH '||pattern||' COLUMNS(a.id AS id)) gt';
   EXCEPTION WHEN OTHERS THEN code:=SQLSTATE;
   END;
   IF code IS DISTINCT FROM state THEN
     RAISE EXCEPTION 'expected % for %, got %',state,pattern,code;
   END IF;
 END LOOP;
END $$;

-- A mixed label still needs access to every selected edge relation.
CREATE ROLE regress_ggc_quant;
GRANT USAGE ON SCHEMA ggc_quant TO regress_ggc_quant;
GRANT SELECT ON g,v,e TO regress_ggc_quant;
SET LOCAL ROLE regress_ggc_quant;
DO $$
DECLARE prefix text;
BEGIN
 IF NOT EXISTS (SELECT FROM GRAPH_TABLE(g MATCH (a IS v)-[IS e]->{1,2}(b IS v)
                                         COLUMNS(b.id AS id)) gt) THEN
   RAISE EXCEPTION 'permitted graph should contain paths';
 END IF;
 FOREACH prefix IN ARRAY ARRAY['/*+ GraphRoute(relational) */ ','/*+ GraphRoute(btree) */ '] LOOP
   BEGIN
     EXECUTE prefix||'SELECT * FROM GRAPH_TABLE(g MATCH (a IS v)-[IS e|f]->{1,2}(b IS v)
                                               COLUMNS(b.id AS id)) gt';
     RAISE EXCEPTION 'missing edge privilege was ignored';
   EXCEPTION WHEN insufficient_privilege THEN NULL;
   END;
 END LOOP;
END $$;
RESET ROLE;
ROLLBACK;
\echo quantified anonymous edges, label combinations and permissions: ok
