#!/usr/bin/env python3
"""LDBC SNB complex reads IC1-IC14 and LSQB q1-q9 at SF1: managed graphs vs DuckLake graphs.

Both graphs are built from the same upstream CSVs. The DuckLake variant writes one Parquet
table per node type and per edge type and endpoint pair, and maps a graph over them.
Every query runs in a process of its own and every result is checked: IC against the upstream
golden answers, LSQB against the official counts.

  run.py load    build missing databases under --output
  run.py bench   run all queries in all variants; writes results.json
"""
import argparse, json, os, re, statistics, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / 'benchmark/ldbc_complex_sf1'), str(ROOT / 'scripts/benchmark')]
import run as ic
import benchmark_lsqb as lsqb

GRAPH = {'ic': 'snb_interactive', 'lsqb': 'lsqb'}
VARIANTS = ['managed', 'managed+csr', 'ducklake', 'ducklake+csr']
lit = ic.lit
IC_NODES = {  # table: (labels, source file key, filter, properties)
    'Comment': ('Comment&Message', 'Comment', '', 'creationDate TIMESTAMP, locationIP VARCHAR, browserUsed VARCHAR, content VARCHAR, length BIGINT'),
    'Post': ('Post&Message', 'Post', '', 'imageFile VARCHAR, creationDate TIMESTAMP, locationIP VARCHAR, browserUsed VARCHAR, language VARCHAR, content VARCHAR, length BIGINT'),
    'Forum': ('Forum', 'Forum', '', 'title VARCHAR, creationDate TIMESTAMP'),
    'Person': ('Person', 'Person', '', 'firstName VARCHAR, lastName VARCHAR, gender VARCHAR, birthday DATE, creationDate TIMESTAMP, locationIP VARCHAR, browserUsed VARCHAR'),
    'Tag': ('Tag', 'Tag', '', 'name VARCHAR, url VARCHAR'),
    'TagClass': ('TagClass', 'Tagclass', '', 'name VARCHAR, url VARCHAR'),
    'City': ('Place&City', 'Place', 'city', 'name VARCHAR, url VARCHAR'),
    'Country': ('Place&Country', 'Place', 'country', 'name VARCHAR, url VARCHAR'),
    'Continent': ('Place&Continent', 'Place', 'continent', 'name VARCHAR, url VARCHAR'),
    'Company': ('Organisation&Company', 'Organisation', 'company', 'name VARCHAR, url VARCHAR'),
    'University': ('Organisation&University', 'Organisation', 'university', 'name VARCHAR, url VARCHAR'),
}
IC_EDGES = [  # source file key, edge label, source table, target table, property
    ('containerOf', 'CONTAINER_OF', 'Forum', 'Post', ''), ('commentHasCreator', 'HAS_CREATOR', 'Comment', 'Person', ''),
    ('postHasCreator', 'HAS_CREATOR', 'Post', 'Person', ''), ('hasInterest', 'HAS_INTEREST', 'Person', 'Tag', ''),
    ('hasMember', 'HAS_MEMBER', 'Forum', 'Person', 'joinDate TIMESTAMP'), ('hasModerator', 'HAS_MODERATOR', 'Forum', 'Person', ''),
    ('commentHasTag', 'HAS_TAG', 'Comment', 'Tag', ''), ('forumHasTag', 'HAS_TAG', 'Forum', 'Tag', ''), ('postHasTag', 'HAS_TAG', 'Post', 'Tag', ''),
    ('hasType', 'HAS_TYPE', 'Tag', 'TagClass', ''), ('commentIsLocatedIn', 'IS_LOCATED_IN', 'Comment', 'Country', ''),
    ('organisationIsLocatedIn', 'IS_LOCATED_IN', 'Company', 'Country', ''), ('organisationIsLocatedIn', 'IS_LOCATED_IN', 'University', 'City', ''),
    ('personIsLocatedIn', 'IS_LOCATED_IN', 'Person', 'City', ''), ('postIsLocatedIn', 'IS_LOCATED_IN', 'Post', 'Country', ''),
    ('isPartOf', 'IS_PART_OF', 'City', 'Country', ''), ('isPartOf', 'IS_PART_OF', 'Country', 'Continent', ''),
    ('isSubclassOf', 'IS_SUBCLASS_OF', 'TagClass', 'TagClass', ''), ('knows', 'KNOWS', 'Person', 'Person', 'creationDate TIMESTAMP'),
    ('likeComment', 'LIKES', 'Person', 'Comment', 'creationDate TIMESTAMP'), ('likePost', 'LIKES', 'Person', 'Post', 'creationDate TIMESTAMP'),
    ('replyOfComment', 'REPLY_OF', 'Comment', 'Comment', ''), ('replyOfPost', 'REPLY_OF', 'Comment', 'Post', ''),
    ('studyAt', 'STUDY_AT', 'Person', 'University', 'classYear BIGINT'), ('workAt', 'WORK_AT', 'Person', 'Company', 'workFrom BIGINT'),
]
GQL_TYPE = {'BIGINT': 'INT64', 'VARCHAR': 'STRING', 'TIMESTAMP': 'LOCAL DATETIME', 'DATE': 'DATE'}


def ic_csv(args):
    folder = args.ic_upstream / 'social_network-sf1-CsvBasic-StringDateFormatter'
    return folder if folder.exists() else args.ic_upstream / 'csv'


def columns(spec):
    return [entry.rsplit(' ', 1) for entry in spec.split(', ')] if spec else []


def graph_ddl(name, nodes, edges):
    """nodes: {table: (labels, props)}; edges: [(table, label, source, target, props)]."""
    def typed(props):
        return ', '.join(f'{c} {GQL_TYPE[t]}' for c, t in props)
    def mapped(props):
        return f" PROPERTIES ({', '.join(f'{c} AS {c}' for c, _ in props)})" if props else ''
    types = [f"({t} :{labels} {{{typed([('id', 'BIGINT')] + props)}}})" for t, (labels, props) in nodes.items()]
    types += [f"DIRECTED EDGE TYPE {t} ({s})-[:{label}{' {' + typed(props) + '}' if props else ''}]->({d})" for t, label, s, d, props in edges]
    tables = [f"VERTEX TABLE lake.main.{t} MAP TO NODE TYPE {t} KEY (id){mapped([('id', '')] + props)}" for t, (_, props) in nodes.items()]
    tables += [f"EDGE TABLE lake.main.{t} MAP TO EDGE TYPE {t} SOURCE (src) REFERENCES NODE TYPE {s} DESTINATION (dst) REFERENCES NODE TYPE {d}{mapped(props)}"
               for t, label, s, d, props in edges]
    return (f"CREATE GRAPH {name} TYPED {{\n  " + ',\n  '.join(types) + "\n} FROM TABLES (\n  " + ',\n  '.join(tables) +
            "\n) OPTIONS (SNAPSHOT_POLICY 'LIVE', ACCESS_MODE 'READ_ONLY', VALIDATE TRUE)")


def attach(args, suite, read_only=True):
    folder = args.output / f'{suite}-lake'
    return (f"LOAD {lit(args.ducklake)}; ATTACH 'ducklake:{folder}/catalog.ducklake' AS lake "
            f"(DATA_PATH '{folder}/data'{', READ_ONLY' if read_only else ''})")


def load_ic_lake(args, db):
    upstream = args.ic_upstream
    files = dict(re.findall(r"COPY (\w+) FROM '../csv/([^']+)'", (upstream / 'ladybugdb/etl/copy.cypher').read_text()))
    csv = lambda key, extra: f"read_csv({lit(ic_csv(args) / files[key])}, delim='|', header=true, quote='', escape='', {extra})"
    nodes, edges = {}, []
    for table, (labels, key, kind, spec) in IC_NODES.items():
        props = columns(spec)
        where = f" WHERE lower(type) = '{kind}'" if kind else ''
        select = ', '.join(['id::BIGINT AS id'] + [f'"{c}"::{t} AS "{c}"' for c, t in props])
        db.query(f"CREATE TABLE lake.main.{table} AS SELECT {select} FROM {csv(key, 'all_varchar=true')}{where} ORDER BY id")
        nodes[table] = (labels, props)
    for key, label, source, target, spec in IC_EDGES:
        props, table = columns(spec), f'{source}_{label}_{target}'
        header = (ic_csv(args) / files[key]).open().readline().strip().split('|')
        names = {f'c{i}': 'VARCHAR' for i in range(len(header))}
        select = ''.join(f', c{header.index(c)}::{t} AS "{c}"' for c, t in props)
        rows = f"SELECT c0::BIGINT AS src, c1::BIGINT AS dst{select} FROM {csv(key, f'columns={names}')}"
        if label == 'KNOWS':  # stored once upstream; the queries expect both directions
            rows += f" UNION ALL SELECT c1::BIGINT, c0::BIGINT{select} FROM {csv(key, f'columns={names}')}"
        # Organisation and Place rows were split by kind above.
        split = ''.join(f" AND {side} IN (SELECT id FROM lake.main.{t})" for side, t in (('src', source), ('dst', target)) if IC_NODES[t][2])
        db.query(f"CREATE TABLE lake.main.{table} AS SELECT * FROM ({rows}) WHERE true{split} ORDER BY src, dst")
        edges.append((table, label, source, target, props))
    return nodes, edges


def load_lsqb_lake(args, db):
    db.query(f"ATTACH {lit(args.output / 'lsqb-managed.duckdb')} AS raw (READ_ONLY)")
    nodes, edges = {}, []
    for name in lsqb.VERTICES:
        db.query(f"CREATE TABLE lake.main.{name} AS SELECT {name}Id AS id FROM raw.main.{name} ORDER BY id")
        nodes[name] = (name + ('&Message' if name in ('Comment', 'Post') else ''), [])
    sources = list(lsqb.FOREIGN_KEYS) + [('raw_knows', 'Person', 'src', 'Person', 'dst', 'KNOWS')]
    for table in lsqb.RELATIONS:
        s, relation, d = table.split('_')
        sources.append((table, s, s + 'Id', d, d + 'Id', re.sub(r'(?<!^)(?=[A-Z])', '_', relation).upper()))
    for table, s, sid, d, did, label in sources:
        name = f'{s}_{label}_{d}'
        db.query(f"CREATE TABLE lake.main.{name} AS SELECT {sid}::BIGINT AS src, {did}::BIGINT AS dst FROM raw.main.{table} "
                 f"WHERE {sid} IS NOT NULL AND {did} IS NOT NULL ORDER BY src, dst")
        edges.append((name, label, s, d, []))
    return nodes, edges


def load(args):
    args.output.mkdir(parents=True, exist_ok=True)
    seconds = json.loads((args.output / 'load.json').read_text()) if (args.output / 'load.json').exists() else {}
    def step(key, path, function):
        if key in seconds:
            return
        assert not path.exists(), f'partial load at {path}; remove it first'
        started = time.perf_counter(); function(); seconds[key] = round(time.perf_counter() - started, 2)
        (args.output / 'load.json').write_text(json.dumps(seconds, indent=2)); print(key, seconds[key], 's', flush=True)
    def managed_ic():
        folder = args.output / 'ic-import'; folder.mkdir(exist_ok=True)
        db = ic.DB(args.output / 'ic-managed.duckdb', args.threads); print(ic.prepare(db, args.ic_upstream, folder)); db.close()
    def managed_lsqb():
        args.data, args.upstream = args.lsqb_data, args.lsqb_upstream
        lsqb.load(args, args.output / 'lsqb-managed.duckdb')
    def lake(suite, function):
        (args.output / f'{suite}-lake').mkdir()
        db = ic.DB(args.output / f'{suite}-control.duckdb', args.threads)
        db.query(attach(args, suite, False)); ddl = graph_ddl(GRAPH[suite], *function(args, db))
        (args.output / f'{suite}-graph.sql').write_text(ddl); db.query(ddl); db.close()
    step('ic-managed', args.output / 'ic-managed.duckdb', managed_ic)
    step('ic-ducklake', args.output / 'ic-control.duckdb', lambda: lake('ic', load_ic_lake))
    step('lsqb-managed', args.output / 'lsqb-managed.duckdb', managed_lsqb)
    step('lsqb-ducklake', args.output / 'lsqb-control.duckdb', lambda: lake('lsqb', load_lsqb_lake))


def check_ic(args, name, rows):
    expected = json.loads((args.ic_upstream / f'expected/{name}.json').read_text())
    if len(rows) != len(expected) or any(len(r) != len(expected[0]) for r in rows):
        return f'{len(rows)} rows, expected {len(expected)}'
    actual = [dict(zip(expected[0], r.values())) for r in rows]
    # Collected values have no order, but the IDs along a path do. IC14 allows ties in any order.
    actual = [{k: sorted(v) if isinstance(v, list) and any(isinstance(x, (str, list)) for x in v) else v for k, v in r.items()} for r in actual]
    if name == 'ic14':
        order = lambda r: json.dumps(r, sort_keys=True)
        actual, expected = sorted(actual, key=order), sorted(expected, key=order)
    return None if actual == expected else 'values differ from the golden answer'


def query_text(args, suite, name):
    if suite == 'ic':
        return (ROOT / f'benchmark/ldbc_complex_sf1/queries/{name}.gql').read_text()
    return lsqb.gql_query(args.lsqb_upstream, int(name[1:]))


def one(args):
    """Child process: one query in one variant."""
    suite, name, variant = args.suite, args.name, args.variant
    storage, _, csr = variant.partition('+')
    started = time.perf_counter()
    db = ic.DB(args.output / f"{suite}-{'managed' if storage == 'managed' else 'control'}.duckdb", args.threads, args.memory)
    db.query(f"SET temp_directory={lit(args.output / 'tmp')}; SET max_temp_directory_size='16GB'")
    if storage == 'ducklake':
        db.query(attach(args, suite))
    for setting in args.setting:
        db.query(setting)
    db.query(f'SESSION SET GRAPH {GRAPH[suite]}')
    result = {'open_ms': (time.perf_counter() - started) * 1000}
    if csr:
        started = time.perf_counter(); db.query(f"CALL gql_build_csr('{GRAPH[suite]}')"); result['csr_ms'] = (time.perf_counter() - started) * 1000
    text, samples = query_text(args, suite, name), []
    try:
        for _ in range(args.runs + 1):
            started = time.perf_counter(); rows = db.query(text, args.timeout); samples.append((time.perf_counter() - started) * 1000)
            if suite == 'ic':
                problem = check_ic(args, name, rows)
            else:
                expected = next(int(line.split('\t')[5]) for line in (args.lsqb_upstream / 'expected-output/expected-output.csv').open()
                                if line.split('\t')[2:4] == ['1', name[1:]])
                value = int(next(iter(rows[0].values()))); problem = None if value == expected else f'{value}, expected {expected}'
            if problem:
                result.update(status='wrong', error=problem); break
        else:
            result.update(status='ok', first_ms=samples[0], median_ms=statistics.median(samples[1:]), samples_ms=samples)
    except Exception as error:
        result.update(status='timeout' if 'nterrupt' in str(error) else 'error', error=str(error).split('\n')[0][:300])
    print('RESULT ' + json.dumps(result), flush=True)
    os._exit(0)


def bench(args):
    path = args.output / 'results.json'
    report = {'commit': ic.git(ROOT, 'rev-parse', 'HEAD'), 'threads': args.threads, 'memory': args.memory, 'runs': args.runs, 'settings': args.setting, 'queries': {}}
    names = [('ic', f'ic{i}') for i in range(1, 15)] + [('lsqb', f'q{i}') for i in range(1, 10)]
    for suite, name in names:
        if args.only and name not in args.only:
            continue
        for variant in args.variants:
            command = [sys.executable, __file__, 'one', '--suite', suite, '--name', name, '--variant', variant] + args.passthrough
            process = subprocess.run(['/usr/bin/time', '-l'] + command, capture_output=True, text=True)
            line = re.search(r'^RESULT (.*)$', process.stdout, re.M); rss = re.search(r'(\d+)\s+maximum resident', process.stderr)
            entry = json.loads(line[1]) if line else {'status': 'crash', 'error': process.stderr[-300:]}
            entry['peak_mb'] = int(rss[1]) // 10**6 if rss else None
            report['queries'].setdefault(name, {})[variant] = entry
            path.write_text(json.dumps(report, indent=2))
            print(f"{name:5} {variant:13} {entry['status']:8} " + (f"first {entry['first_ms']:8.1f}  median {entry['median_ms']:8.1f} ms  {entry['peak_mb']} MB"
                  if entry['status'] == 'ok' else entry.get('error', '')[:170]), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('action', choices=['load', 'bench', 'one'])
    parser.add_argument('--output', type=Path, default=ROOT / 'build/benchmarks/sf1-ducklake')
    parser.add_argument('--ic-upstream', type=Path, default=Path.home() / 'graph-benchmark-ldbc-complex')
    parser.add_argument('--lsqb-upstream', type=Path, default=ROOT / 'build/benchmarks/lsqb/lsqb-242cb2fd31340ca688954cb94794d74c0d5b6f92')
    parser.add_argument('--lsqb-data', type=Path, default=ROOT / 'build/benchmarks/lsqb/social-network-sf1-merged-fk')
    parser.add_argument('--ducklake', default=os.environ.get('DUCKGQL_DUCKLAKE_EXTENSION'), help='path of the DuckLake extension')
    parser.add_argument('--cli', type=Path, default=ROOT / 'build/release/duckdb')
    parser.add_argument('--threads', type=int, default=4); parser.add_argument('--memory', default='8GB')
    parser.add_argument('--runs', type=int, default=5); parser.add_argument('--timeout', type=float, default=60)
    parser.add_argument('--variants', nargs='+', default=VARIANTS); parser.add_argument('--only', nargs='+')
    parser.add_argument('--setting', action='append', default=[])
    parser.add_argument('--suite'); parser.add_argument('--name'); parser.add_argument('--variant')
    args = parser.parse_args(); args.memory_limit = args.memory
    if not args.ducklake:
        parser.error('set DUCKGQL_DUCKLAKE_EXTENSION or pass --ducklake')
    args.output, args.passthrough = args.output.resolve(), ['--threads', str(args.threads), '--memory', args.memory, '--runs', str(args.runs),
        '--timeout', str(args.timeout), '--output', str(args.output), '--ducklake', args.ducklake] + [x for s in args.setting for x in ('--setting', s)]
    if args.action == 'load':
        args.timeout = 1800
    {'load': load, 'bench': bench, 'one': one}[args.action](args)


if __name__ == '__main__':
    main()
