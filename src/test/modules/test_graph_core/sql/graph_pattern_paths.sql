\set ECHO none
BEGIN;
SET LOCAL client_min_messages=warning;
SET LOCAL jit=off;
CREATE SCHEMA ggc_pattern;
SET LOCAL search_path=ggc_pattern,pg_catalog;
CREATE TABLE people(id bigint PRIMARY KEY);
CREATE TABLE classes(id integer PRIMARY KEY);
CREATE TABLE books(id smallint PRIMARY KEY);
CREATE TABLE enrollments(id smallint PRIMARY KEY, src bigint NOT NULL, dst integer NOT NULL);
CREATE TABLE readings(id integer PRIMARY KEY, src integer NOT NULL, dst smallint NOT NULL);
CREATE TABLE authors(id bigint PRIMARY KEY, src smallint NOT NULL, dst bigint NOT NULL);
CREATE TABLE peers(id bigint PRIMARY KEY, src bigint NOT NULL, dst bigint NOT NULL);
INSERT INTO people VALUES (1),(2),(1099511627777);
INSERT INTO classes VALUES (1),(2),(-1);
INSERT INTO books VALUES (1),(-1);
-- Identity 1 occurs in every vertex and edge table. There are two distinct
-- edges from person 1 to course 1, but only one actual self-loop on person 1.
-- The two rows referring to missing course 99 must never form a path.
INSERT INTO enrollments VALUES
 (1,1,1),(2,1,1),(3,1,2),(4,2,1),(5,1099511627777,-1),(6,1,99);
INSERT INTO readings VALUES (1,1,1),(2,2,1),(3,-1,-1),(4,99,1);
INSERT INTO authors VALUES (1,1,1),(2,1,2),(3,-1,1099511627777);
INSERT INTO peers VALUES (1,1,1),(2,2,1);
CREATE INDEX ON enrollments(src);
CREATE INDEX ON enrollments(dst);
CREATE INDEX ON readings(src);
-- No index on readings.dst. Inbound expansion must still see these rows.
CREATE INDEX ON authors(src);
CREATE INDEX ON authors(dst);
CREATE INDEX ON peers(src);
CREATE INDEX ON peers(dst);
CREATE PROPERTY GRAPH g VERTEX TABLES(
 people AS person KEY(id) NO PROPERTIES,
 classes AS course KEY(id) NO PROPERTIES,
 books AS book KEY(id) NO PROPERTIES)
 EDGE TABLES(
 enrollments AS takes KEY(id) SOURCE KEY(src) REFERENCES person(id)
   DESTINATION KEY(dst) REFERENCES course(id) NO PROPERTIES,
 readings AS uses_book KEY(id) SOURCE KEY(src) REFERENCES course(id)
   DESTINATION KEY(dst) REFERENCES book(id) NO PROPERTIES,
 authors AS written_by KEY(id) SOURCE KEY(src) REFERENCES book(id)
   DESTINATION KEY(dst) REFERENCES person(id) NO PROPERTIES,
 peers AS knows KEY(id) SOURCE KEY(src) REFERENCES person(id)
   DESTINATION KEY(dst) REFERENCES person(id) NO PROPERTIES);

-- Derive valid directed arcs independently, joining on both element and
-- key. Never coerce IDs into the width of the narrowest participating type.
CREATE VIEW typed_arcs AS
 SELECT 'person'::text AS origin,p.id AS src,'course'::text AS dest,c.id::bigint AS dst,
        'takes'::text AS rel,e.id::bigint AS eid
 FROM enrollments e JOIN people p ON p.id=e.src JOIN classes c ON c.id=e.dst
 UNION ALL
 SELECT 'course',c.id,'book',b.id,'uses_book',e.id
 FROM readings e JOIN classes c ON c.id=e.src JOIN books b ON b.id=e.dst
 UNION ALL
 SELECT 'book',b.id,'person',p.id,'written_by',e.id
 FROM authors e JOIN books b ON b.id=e.src JOIN people p ON p.id=e.dst
 UNION ALL
 SELECT 'person',p.id,'person',q.id,'knows',e.id
 FROM peers e JOIN people p ON p.id=e.src JOIN people q ON q.id=e.dst;

CREATE FUNCTION pg_temp.check_pattern(usage_mode text, dir text, kind text, lo int, limit_k int)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE mismatch boolean;
BEGIN
 WITH RECURSIVE arcs AS (
   SELECT * FROM typed_arcs WHERE dir<>'in'
   UNION ALL
   SELECT dest,dst,origin,src,rel,eid FROM typed_arcs
    WHERE dir='in' OR (dir='both' AND (origin,src)<>(dest,dst))
 ), walks(element,endpoint,n,vs,es,vnames,enames,closed) AS (
   SELECT 'person'::text,1::bigint,0,ARRAY[1::bigint],ARRAY[]::bigint[],
          ARRAY['person']::text[],ARRAY[]::text[],false
   UNION ALL
   SELECT a.dest,a.dst,w.n+1,w.vs||a.dst,w.es||a.eid,w.vnames||a.dest,w.enames||a.rel,
          usage_mode='simple' AND (a.dest,a.dst)=('person',1)
   FROM walks w JOIN arcs a ON (w.element,w.endpoint)=(a.origin,a.src)
   WHERE w.n<3 AND NOT w.closed AND CASE usage_mode
     WHEN 'walk' THEN true
     WHEN 'trail' THEN NOT EXISTS (SELECT FROM unnest(w.enames,w.es) AS x(alias,id)
                                  WHERE (x.alias,x.id)=(a.rel,a.eid))
     ELSE (usage_mode='simple' AND (a.dest,a.dst)=('person',1)) OR
          NOT EXISTS (SELECT FROM unnest(w.vnames,w.vs) AS x(alias,id)
                      WHERE (x.alias,x.id)=(a.dest,a.dst))
   END
 ), eligible AS MATERIALIZED (
   SELECT *,row_number() OVER by_distance AS rn,dense_rank() OVER by_distance AS grp
   FROM walks WHERE n>=lo WINDOW by_distance AS (PARTITION BY element,endpoint ORDER BY n)
 ), wanted AS MATERIALIZED (
   SELECT element,endpoint,n FROM eligible WHERE CASE kind
    WHEN 'paths' THEN true
    WHEN 'reachable' THEN rn=1
    WHEN 'shortest' THEN rn=1
    WHEN 'all_shortest' THEN grp=1
    WHEN 'shortest_k' THEN rn<=limit_k
    WHEN 'shortest_groups' THEN grp<=limit_k
   END
 ), got AS MATERIALIZED (
   SELECT * FROM pg_catalog.graph_pattern_paths('g',ARRAY['takes','uses_book','written_by','knows'],
      'person',1,NULL,NULL,lo,3,kind,usage_mode,dir,limit_k)
 )
 -- Exact witnesses including both identity arrays, with free choice of
 -- equally short ties. Count witnesses per typed endpoint and distance.
 SELECT EXISTS (TABLE got EXCEPT ALL SELECT 1::bigint,endpoint,n,vs,es,vnames,enames FROM eligible)
    OR EXISTS (SELECT vertex_elements[hops+1],end_vertex,hops FROM got EXCEPT ALL TABLE wanted)
    OR EXISTS (TABLE wanted EXCEPT ALL SELECT vertex_elements[hops+1],end_vertex,hops FROM got)
 INTO mismatch;
 IF mismatch THEN
   RAISE EXCEPTION 'typed path mismatch: % % % min=% k=%',usage_mode,dir,kind,lo,limit_k;
 END IF;
END $$;

DO $$
DECLARE kind text; usage_mode text; dir text;
BEGIN
 FOREACH usage_mode IN ARRAY ARRAY['walk','trail','acyclic','simple'] LOOP
   FOREACH dir IN ARRAY ARRAY['out','in','both'] LOOP
     FOREACH kind IN ARRAY ARRAY['paths','reachable','shortest','all_shortest',
                                 'shortest_k','shortest_groups'] LOOP
       PERFORM pg_temp.check_pattern(usage_mode,dir,kind,0,
         CASE WHEN kind IN ('shortest_k','shortest_groups') THEN 2 ELSE 1 END);
     END LOOP;
     PERFORM pg_temp.check_pattern(usage_mode,dir,'all_shortest',2,1);
   END LOOP;
 END LOOP;
END $$;

DO $$
DECLARE choices text[]:=ARRAY['uses_book','takes']; answers bigint[][];
BEGIN
 -- All three shortest paths must survive. IDs (takes,1) and (uses_book,1)
 -- represent different edges, and all three vertices may have local ID 1.
 SELECT array_agg(edge_ids ORDER BY edge_ids) INTO answers
 FROM graph_pattern_paths('g',choices,'person',1,'book',1,0,NULL,
                          'all_shortest','trail','out',1);
 IF answers IS DISTINCT FROM ARRAY[[1,1],[2,1],[3,2]]::bigint[] THEN
   RAISE EXCEPTION 'wrong typed shortest trail set: %',answers;
 END IF;
 IF NOT EXISTS (
   SELECT FROM graph_pattern_paths('g',choices,'book',-1,'person',1099511627777,
                                  0,2,'shortest','acyclic','in',1)
   WHERE vertex_ids=ARRAY[-1,-1,1099511627777]::bigint[] AND edge_ids=ARRAY[3,5]::bigint[]
     AND vertex_elements=ARRAY['book','course','person'] AND edge_elements=choices
 ) THEN RAISE EXCEPTION 'mixed-width inbound witness lost'; END IF;
 IF EXISTS (SELECT FROM graph_pattern_paths('g',choices,'person',1,'course',1,
                                            0,0,'paths','walk','out',1)) OR
    EXISTS (SELECT FROM graph_pattern_paths('g',choices,'person',1,'course',99,
                                            1,1,'paths','walk','out',1)) OR
    NOT EXISTS (
      SELECT FROM graph_pattern_paths('g',choices,'person',1,'person',1,
                                      0,0,'paths','walk','out',1)
      WHERE vertex_elements=ARRAY['person'] AND vertex_ids=ARRAY[1::bigint]
        AND edge_elements='{}'::text[] AND edge_ids='{}'::bigint[]
    ) THEN RAISE EXCEPTION 'incorrect endpoint identity or zero-hop path'; END IF;
 BEGIN
   PERFORM FROM graph_pattern_paths('g',ARRAY['takes','takes'],'person',1,NULL,NULL,
                                    1,1,'paths','walk','out',1);
   RAISE EXCEPTION 'duplicate edge alias was accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL;
 END;
 BEGIN
   PERFORM FROM graph_pattern_paths('g',choices,'person',1,'book',NULL,
                                    1,2,'shortest','walk','out',1);
   RAISE EXCEPTION 'target element without a local key was accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL;
 END;
 BEGIN
   PERFORM FROM graph_pattern_paths('g',choices,'person',1,NULL,1,
                                    1,2,'shortest','walk','out',1);
   RAISE EXCEPTION 'ambiguous target key without an element was accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL;
 END;
END $$;

-- A user can search through the granted subset, but may not add an edge
-- table without SELECT or traverse a vertex table after a grant is revoked.
CREATE ROLE regress_ggc_pattern;
GRANT USAGE ON SCHEMA ggc_pattern TO regress_ggc_pattern;
GRANT SELECT ON g,people,classes,books,enrollments TO regress_ggc_pattern;
SET LOCAL ROLE regress_ggc_pattern;
DO $$ BEGIN
 IF (SELECT count(*) FROM graph_pattern_paths('g',ARRAY['takes'],'person',1,'course',1,
                                             1,1,'paths','walk','out',1))<>2 THEN
   RAISE EXCEPTION 'permitted subset lost a parallel edge';
 END IF;
 BEGIN
   PERFORM FROM graph_pattern_paths('g',ARRAY['takes','uses_book'],'person',1,'book',1,
                                    2,2,'paths','walk','out',1);
   RAISE EXCEPTION 'ungranted edge table exposed';
 EXCEPTION WHEN insufficient_privilege THEN NULL;
 END;
END $$;
RESET ROLE;
GRANT SELECT ON readings TO regress_ggc_pattern;
REVOKE SELECT ON classes FROM regress_ggc_pattern;
SET LOCAL ROLE regress_ggc_pattern;
DO $$ BEGIN
 PERFORM FROM graph_pattern_paths('g',ARRAY['takes','uses_book'],'person',1,'book',1,
                                  2,2,'paths','walk','out',1);
 RAISE EXCEPTION 'ungranted intermediate vertex table exposed';
EXCEPTION WHEN insufficient_privilege THEN NULL;
END $$;
RESET ROLE;
ROLLBACK;
\echo typed graph paths, element identity and permissions: ok
