import argparse
import json
import re
import zlib
from pathlib import Path


PAGE_MODULES = {
    'async_context': 'async_hooks',
    'single-executable-applications': 'sea',
    'stream_iter': 'stream/iter',
    'tracing': 'trace_events',
    'webstreams': 'stream/web',
}

PREFIX_MODULES = {
    'dnsPromises': 'dns/promises',
    'fsPromises': 'fs/promises',
    'netPromises': 'net/promises',
    'readlinePromises': 'readline/promises',
    'streamConsumers': 'stream/consumers',
    'timersPromises': 'timers/promises',
}

TYPE_ONLY = {
    'async_hooks': {'RunScope', 'AsyncHook'},
    'crypto': {'Mac'},
    'diagnostics_channel': {'RunStoresScope', 'TracingChannel', 'BoundedChannelScope'},
    'events': {'Event', 'EventTarget', 'CustomEvent', 'NodeEventTarget'},
    'fs': {'FSWatcher', 'StatWatcher', 'StatFs'},
    'fs/promises': {'FileHandle'},
    'http2': {'Http2Session', 'ServerHttp2Session', 'ClientHttp2Session', 'Http2Stream',
              'ClientHttp2Stream', 'ServerHttp2Stream', 'Http2Server', 'Http2SecureServer'},
    'perf_hooks': {'PerformanceNodeEntry', 'PerformanceNodeTiming', 'Histogram',
                   'ELDHistogram', 'RecordableHistogram', 'SlidingWindowHistogram'},
    'readline': {'InterfaceConstructor'},
    'sqlite': {'SQLTagStore'},
    'stream/iter': {'Share', 'SyncShare'},
    'timers': {'Immediate', 'Timeout'},
    'v8': {'SyncCPUProfileHandle', 'SyncHeapProfileHandle', 'CPUProfileHandle', 'HeapProfileHandle'},
    'worker_threads': {'Lock', 'LockManager'},
    'zlib': {'Options', 'BrotliOptions', 'ZlibBase', 'ZstdOptions'},
}

HEADING = re.compile(r'^(#{2,}) (.+)$', re.M)
API = re.compile(r'(?:(Class|Event|Static method|Static property): )?`([^`]+)`$')
PARAMETER = re.compile(r'^(\s*)\* `(\.{3})?([\w$]+|\[Symbol\.(?:asyncDispose|dispose)\])(\([^`]*\))?`:?[^\S\n]+\{([^}]+)\}')
UNTYPED = re.compile(r'^( *)\* `(?:\.\.\.)?([a-zA-Z_$][\w$]*)(?:\([^`]*\))?`(?=[:\s]|$)')
FIELD = re.compile(r'^\* (?:(Type|Returns): )?\{([^}]+)\}')
EXTENDS = re.compile(r'^\* Extends:? (?:\{([^}]+)\}|\[`([^`]+)`\])', re.M)
VERSION = re.compile(r'^(added|deprecated):\s*(?:- )?(v[\w.-]+)', re.M)
CONTAINER = re.compile(r'(Promise|Iterator|AsyncIterator|AsyncIterableIterator)<(.+)>')
SYMBOL = re.compile(r'(.+)\[Symbol\.(iterator|asyncIterator|dispose|asyncDispose|toPrimitive)\]')
LINK = re.compile(r'\[([^\[\]\n]+)\](?:\[([^\]\n]*)\]|\(([^)\n]+)\))')
# Skip inline code, including literal braces in examples and file names.
DOC_TYPE = re.compile(r'`[^`]*`|\{((?:(?:\w+\.)?[A-Z]\w*|bigint|boolean|number|string|undefined)(?:\|[\w.]+)*)\}')


def documentation_links(source, page):
    links = {key.casefold(): href for key, href in re.findall(r'^\[([^\]\n]+)\]:\s+(\S+)', source, re.M)}

    def replace(match):
        label, key, href = match.groups()
        href = href or links.get((key or label).casefold())
        if not href:
            return match[0]
        if href.startswith('#'):
            href = page.name + href
        if re.match(r'^[\w.-]+\.md(?:#|$)', href):
            href = 'https://nodejs.org/api/' + href.replace('.md', '.html', 1)
        return f'[{label}]({href})'

    return replace


def parameters(args, descriptions):
    # In "a[, b][, c]", c can occupy b's position. In "a[, b[, c]]",
    # omitting b also omits c. Keep the boundary for overload generation.
    result = []
    depth = 0
    for token in re.finditer(r'\[|\]|(\.\.\.)?([a-zA-Z_$][\w$]*)', args.partition(')')[0]):
        if token[0] == '[':
            depth += 1
        elif token[0] == ']':
            depth -= 1
            if result and depth == 0:
                result[-1]['endGroup'] = True
        else:
            rest, key = token.groups()
            item = descriptions.get(key, {'name': key, 'type': 'unknown'}).copy()
            if depth:
                item['optional'] = True
            if rest:
                item['rest'] = True
            result.append(item)
    if result:
        result[-1].pop('endGroup', None)
    return result


def parse_section(title, body, parent, *, callback=False):
    if obj := re.fullmatch(r'`(\w+)` object|(?:Interface|[Tt]ype|Callback): `(\w+)`', title):
        entry = parse_section(f'Class: `{obj[1] or obj[2]}`', body, parent, callback=title.startswith('Callback:'))
        entry['typeOnly'] = True
        return entry
    match = API.fullmatch(title)
    if not match:
        return
    label, signature = match.groups()
    qualified, _, args = signature.partition('(')
    qualified, _, base = qualified.removeprefix('new ').partition(' extends ')
    owner, _, name = qualified.rpartition('.')
    if label == 'Event':
        owner, name = '', qualified.strip("'")
        kind = 'event'
    elif symbol := SYMBOL.fullmatch(qualified):
        owner, name = symbol[1], f'[Symbol.{symbol[2]}]'
        kind = 'method'
    elif '[' in qualified or ').' in signature:
        return
    elif not re.fullmatch(r'[a-zA-Z_$][\w$]*', name):
        return
    elif label == 'Class':
        kind = 'class'
        if owner and owner[0].isupper():
            # Distinguish nested classes with the same short name, such as
            # QuicEndpoint.Stats and QuicStream.Stats.
            name = qualified
    elif signature.startswith('new ') or (not owner and name == parent and args):
        kind = 'constructor'
    else:
        kind = 'method' if args else 'property'
    entry = {'name': name, 'kind': kind, 'signature': signature}
    if owner:
        entry['owner'] = owner
        if kind == 'class' and name == qualified:
            entry['typeOnly'] = True
    if parent:
        entry['className'] = parent
    if label in ('Static method', 'Static property'):
        entry['static'] = True

    for key, version in VERSION.findall(body):
        entry['since' if key == 'added' else key] = version
    body = re.sub(r'<!--.*?-->', '', body, flags=re.S).strip()
    if kind == 'class':
        extends = EXTENDS.search(body)
        if extends or base:
            entry['extends'] = base or extends[1] or extends[2]
        if name.endswith(('Options', 'Settings')):
            entry['properties'] = [
                {'name': param[3], 'type': param[5].replace('\\', '')}
                for line in body.splitlines() if (param := PARAMETER.match(line)) and not param[1]
            ]
    if re.search(r'^> Stability: 0 - Deprecated', body, re.M):
        entry.setdefault('deprecated', True)
    if not args and kind == 'property' and name in ('arch', 'platform') and owner == 'process':
        entry['values'] = list(dict.fromkeys(re.findall(r"`'(\w+)'`", body)))
    params = []
    parents = []
    # Some signatures have an introduction before their parameter list.
    introduction = ''
    fields = re.search(r'^\* (?:`[^\n`]+`:?|Returns:)[^\S\n]+\{', body, re.M) if args else None
    if kind == 'property':
        fields = re.search(r'^\* Type: \{', body, re.M)
    if fields:
        introduction = body[:fields.start()].strip()
        body = body[fields.start():]
    for paragraph in re.split(r'\n{2,}', body):
        if paragraph.startswith(('>', '<', ':::')):
            continue
        # Nested lists may contain blank lines and indented examples before
        # the next parameter or the top-level Returns item.
        if not paragraph.startswith(('* ', '  ')):
            if paragraph and not paragraph.startswith(('```', '[')):
                entry['summary'] = ' '.join(paragraph.split())
            break
        for line in re.sub(r'\n +(?=[^ *])', ' ', paragraph).splitlines():
            field = FIELD.match(line)
            if field:
                key = 'returns' if field[1] == 'Returns' else 'type'
                entry[key] = field[2].replace('\\', '')
                parents = [(-1, entry)]
                if generic := CONTAINER.fullmatch(entry[key]):
                    entry[key] = generic[1]
                    entry['resolves' if generic[1] == 'Promise' else 'yields'] = generic[2]
                continue
            nested_return = re.match(r'^( +)\* Returns: \{([^}]+)\}', line)
            if nested_return:
                while parents and parents[-1][0] >= len(nested_return[1]):
                    parents.pop()
                if parents and 'Function' in parents[-1][1].get('type', '').split('|'):
                    parents[-1][1]['returns'] = nested_return[2].replace('\\', '')
                continue
            param = PARAMETER.match(line)
            if not param:
                missing = UNTYPED.match(line)
                if missing and not re.match(r'^[A-Z]+_', missing[2]):
                    # Constant lists describe possible values, not option fields.
                    depth = len(missing[1])
                    while parents and parents[-1][0] >= depth:
                        parents.pop()
                    container = parents[-1][1] if parents else {}
                    types = {part.strip() for part in container.get('type', '').split('|')}
                    if depth and (types.intersection({'Object', 'Function'}) or container.get('returns') == 'Object'):
                        raise ValueError(f'{entry["signature"]}: missing type for {missing[2]}')
                if line.startswith('* '):
                    parents.clear()
                continue
            indent, rest, key, call, value = param.groups()
            value = value.replace('\\', '')
            item = {'name': key, 'type': value}
            description = line[param.end():].strip()
            if description:
                item['summary'] = description
                if indent and description.startswith('Required.'):
                    item['optional'] = False
                elif indent and description.startswith('Optional.'):
                    item['optional'] = True
                default = re.search(r'\*\*Default:\*\* `(\w+)\.\w+\(', description)
                if default and default[1] in value.split('|'):
                    item['defaultType'] = default[1]
            if call:
                item['signature'] = key + call
            if rest:
                item['rest'] = True
            if not indent:
                parents.clear()
                params.append(item)
            else:
                while parents and parents[-1][0] >= len(indent):
                    parents.pop()
                if not parents:
                    continue
                parent = parents[-1][1]
                key = 'returnProperties' if parent is entry and 'returns' in entry else 'properties'
                parent.setdefault(key, []).append(item)
            parents.append((len(indent), item))
    if introduction and 'summary' not in entry and not introduction.startswith(('>', '<', ':::', '[')):
        entry['summary'] = ' '.join(introduction.split('\n\n')[0].split())
    if args:
        # A subclass can link to the complete set of parent overloads under
        # a short heading without restating their arguments.
        if args == ')' and f'This method is identical to [`{signature}`]' in body:
            entry['inherited'] = True
        descriptions = {param['name']: param for param in params}
        # A positional overload can share its descriptions with an options
        # object, as in util.inspect(object, showHidden, depth, colors).
        if 'options' in descriptions and 'options' not in args:
            for field in descriptions['options'].get('properties', []):
                descriptions.setdefault(field['name'], field)
        entry['parameters'] = parameters(args, descriptions)
        for param in entry['parameters']:
            if param['name'] not in descriptions:
                pattern = r'^\* `(?:\.\.\.)?' + re.escape(param['name']) + r'`'
                if re.search(pattern, introduction, re.M) or re.search(pattern, body, re.M):
                    raise ValueError(f'{signature}: missing type for {param["name"]}')
    elif callback:
        entry['type'] = 'Function'
        entry['parameters'] = params
    elif kind == 'event' and params:
        entry['parameters'] = params
    if owner == 'filehandle' and name in ('read', 'write', 'readv', 'writev'):
        # FileHandle I/O returns the original input, including options.buffer
        # and the string passed to write(string) under the key "buffer".
        for field in entry.get('returnProperties', []):
            if field['name'] not in ('buffer', 'buffers'):
                continue
            source = 'string' if field['type'] == 'string' else field['name']
            for param in entry['parameters']:
                if param['name'] == source and param['type'] == field['type']:
                    field['reference'] = source
                for option in param.get('properties', []):
                    if option['name'] == source and option['type'] == field['type']:
                        field['reference'] = f"{param['name']}.{source}"
    return entry


def format_descriptions(entry, replace):
    if 'summary' in entry:
        summary = LINK.sub(replace, entry['summary'])
        entry['summary'] = DOC_TYPE.sub(lambda m: f'`{m[1]}`' if m[1] else m[0], summary)
    for key in ('parameters', 'properties', 'returnProperties'):
        for field in entry.get(key, []):
            format_descriptions(field, replace)
            if 'signature' in field and 'properties' in field:
                args = field['signature'].partition('(')[2]
                optional = {p['name'] for p in parameters(args, {}) if p.get('optional')}
                for child in field['properties']:
                    if child['name'] in optional:
                        child['optional'] = True


def unique_keys(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f'Duplicate overload key: {key}')
        result[key] = value
    return result


def apply_overloads(entry, variants):
    # typings/overloads.json refines a documented signature in declaration
    # order. An empty variant retains the original signature as a fallback.
    # Match by page and signature so stale entries fail during the build.
    signature = entry['signature']
    if entry['kind'] not in ('constructor', 'method'):
        raise ValueError(f'{signature}: overloads require a callable')
    names = {p['name'] for p in entry['parameters']}
    if not isinstance(variants, list) or not variants:
        raise ValueError(f'{signature}: expected a nonempty array of overloads')
    for variant in variants:
        if not isinstance(variant, dict) or variant.keys() - {'generic', 'parameters', 'returns', 'required'}:
            raise ValueError(f'{signature}: invalid overload {variant}')
        overrides = variant.get('parameters', {})
        required = variant.get('required', [])
        if (not isinstance(overrides, dict) or overrides.keys() - names or
                not isinstance(required, list) or any(not isinstance(key, str) or key not in names
                                                     for key in required)):
            raise ValueError(f'{signature}: invalid overload {variant}')
        fragments = [variant[key] for key in ('generic', 'returns') if key in variant]
        if any(not isinstance(value, str) or not value.strip() for value in (*overrides.values(), *fragments)):
            raise ValueError(f'{signature}: expected nonempty TypeScript fragments')
    entry['overloads'] = variants


def additional_fields(body, entry):
    # Some sections list fields separately after the signature's parameter list.
    parameters = {p['name'] for p in entry['parameters']}
    fields = [{'name': field[3], 'type': field[5]} for line in body.splitlines()
              if (field := PARAMETER.match(line)) and not field[1] and field[3] not in parameters]
    if not fields:
        raise ValueError(f'{entry["signature"]}: missing field list')
    return fields


def collect(page, modules, overloads):
    base = PAGE_MODULES.get(page.stem, page.stem)
    if base in ('cli', 'errors', 'esm', 'n-api', 'permissions', 'environment_variables'):
        return
    source = page.read_text(encoding='utf-8')
    source = re.sub(r'^```[^\n]*\n.*?^```\s*$', '', source, flags=re.S | re.M)
    replace = documentation_links(source, page)
    if base == 'ffi':
        constants = re.findall(r"^\* `ffi\.types\.(\w+)` = `('\w+')`$", source, re.M)
        if not constants:
            raise ValueError('Missing ffi.types constants')
        modules.setdefault(base, []).append({
            'name': 'types', 'kind': 'property', 'signature': 'ffi.types', 'type': 'Object',
            'properties': [{'name': name, 'type': 'string', 'tsType': value, 'readonly': True}
                           for name, value in constants],
        })
    if base == 'dns':
        resolver_methods = {}
        for name in re.findall(r'^\* `dns\.([A-Z0-9]+)`:', source, re.M):
            flag = name in ('ADDRCONFIG', 'ALL', 'V4MAPPED')
            for module in (('dns',) if flag else ('dns', 'dns/promises')):
                modules.setdefault(module, []).append({
                    'name': name, 'kind': 'property', 'signature': f'dns.{name}',
                    'type': 'number' if flag else 'string',
                })
    sections = list(HEADING.finditer(source))
    parent = None
    section = None
    for index, heading in enumerate(sections):
        level = len(heading[1])
        if level == 2:
            section = heading[2]
        if base == 'modules' and (section != 'The module scope' or level != 3):
            continue
        if parent and level <= parent[0] and not heading[2].startswith('Static '):
            parent = None
        # Adjacent overload headings share a single parameter list.
        start = heading.end()
        end = len(source)
        for following in sections[index + 1:]:
            end = following.start()
            current_name = heading[2].partition('(')[0]
            next_name = following[2].partition('(')[0]
            if (source[start:end].strip() or following[1] != heading[1] or '(' not in heading[2] or
                    (next_name not in (current_name, current_name + 'Sync') and
                     following[2].partition('(')[2] != heading[2].partition('(')[2])):
                break
            start = following.end()
            end = len(source)
        body = source[start:end]
        # Index headings introduce the actual overloads below them. They
        # do not imply another signature that can be called without arguments.
        if ((heading[2].endswith('()`') and 'Possible signatures:' in body) or
                (base == 'dns' and section == 'Implementation considerations')):
            continue
        if base == 'buffer' and heading[2].startswith('`buf.<encoding>'):
            # One heading describes every method listed in the encoding table.
            for encoding in re.findall(r'^\| `buf\.(\w+?)(?:Slice|Write)\(\)`', body, re.M):
                title = heading[2].replace('<encoding>', encoding)
                modules[base].append(parse_section(title, body, 'Buffer'))
            continue
        title = heading[2]
        if base == 'stream/iter' and title == 'Writer interface':
            title = 'Interface: `Writer`'
        if base == 'stream/iter' and title == '`broadcast([options])`':
            modules[base].append({'kind': 'class', 'name': 'Broadcast', 'typeOnly': True,
                                  'signature': 'Broadcast'})
        if base == 'vfs' and title in ('Synchronous API', 'Callback API', 'Promise API'):
            collect_vfs_methods(modules[base], title, body)
            continue
        if base == 'http2' and title == 'Settings object':
            title = '`Settings` object'
        entry = parse_section(title, body, parent[1] if parent else None)
        if not entry:
            continue
        if entry['signature'] in overloads:
            apply_overloads(entry, overloads.pop(entry['signature']))
        format_descriptions(entry, replace)
        summary = entry.get('summary', '')
        if (entry['kind'] == 'method' and (not entry.get('className') or base == 'console') and
                (not entry['parameters'] or summary.startswith('Alias for '))):
            alias = re.search(r'[Aa]lias (?:for|of) \[?`' + re.escape(base) + r'\.(\w+)\(\)`', summary)
            if alias:
                entry['aliasOf'] = alias[1]
        if base == 'net' and entry['signature'] == 'socket.connect(options[, connectListener])':
            entry['parameters'][0]['properties'] = additional_fields(body, entry)
        if base == 'module' and entry['name'] in ('load', 'resolve'):
            continue
        if base == 'assert' and entry['kind'] == 'constructor' and entry['name'] == 'AssertionError':
            # The constructor lists instance properties after its options.
            for field in additional_fields(body, entry):
                modules[base].append({**field, 'kind': 'property', 'className': entry['name'],
                                      'signature': f'assertionError.{field["name"]}'})
        owner = entry.get('owner', '')
        if base == 'dns' and entry['kind'] == 'class' and entry['name'] == 'Resolver':
            # Both resolver classes list the module methods they share.
            resolver_methods[PREFIX_MODULES.get(owner, base)] = set(
                re.findall(r'\[`resolver\.(\w+)\(\)`\]', body))
        if base == 'async_hooks' and parent and parent[1] == 'AsyncHook':
            if not owner:
                continue
            if owner == base:
                entry.pop('className', None)
        if base in ('diagnostics_channel', 'v8') and not owner and level >= 4 and entry['kind'] != 'constructor':
            continue
        if base == 'console' and owner == 'console':
            entry.pop('className', None)
        if base == 'cluster' and entry['name'] == 'schedulingPolicy':
            for constant in dict.fromkeys(re.findall(r'`cluster\.(SCHED_\w+)`', body)):
                modules[base].append({'name': constant, 'kind': 'property', 'type': 'integer',
                                      'signature': f'cluster.{constant}'})
        if base == 'perf_hooks' and entry['name'] == 'performance':
            modules.setdefault(base, []).append({'name': 'Performance', 'kind': 'class',
                                                 'signature': 'Performance', 'extends': 'EventTarget'})
            entry['type'] = 'Performance'
        if base == 'perf_hooks' and owner == 'performance':
            entry['className'] = 'Performance'
        if base == 'url' and owner == 'urlObject':
            entry['className'] = 'Url'
        if base == 'globals' and owner == 'navigator':
            entry['className'] = 'Navigator'
        if base == 'stream/web' and entry['kind'] == 'property':
            entry['readonly'] = True
        if base == 'stream/web' and owner == 'ReadableStream':
            entry['className'] = owner
            entry['static'] = True
        if base == 'timers' and owner == 'timersPromises.scheduler':
            entry['owner'] = 'scheduler'
        if base == 'stream' and not parent and owner:
            # Stream implementer APIs live in a separate section.
            target = owner.removeprefix('stream.').capitalize()
            if entry['kind'] == 'constructor':
                target = entry['name']
            if target in ('Readable', 'Writable', 'Duplex', 'Transform'):
                if entry['signature'].endswith(('(0)', "('')")):
                    continue
                entry['className'] = target
                if owner.startswith('stream.'):
                    entry['static'] = True
        module = PREFIX_MODULES.get(owner.partition('.')[0], base)
        if base == 'dns' and section == 'DNS promises API' and owner == 'resolver':
            entry['className'] = 'Resolver'
            module = 'dns/promises'
        elif base == 'util' and owner == 'util.types':
            module = 'util/types'
        elif base == 'formats' and owner in ('jsonc', 'yaml'):
            module = 'formats/' + owner
        elif base == 'stream' and owner == 'stream' and entry['name'] in ('pipeline', 'finished'):
            if 'callback' not in entry['signature']:
                module = 'stream/promises'
        elif base == 'inspector' and section == 'Promises API':
            module = 'inspector/promises'
        elif base == 'fs' and (entry['name'] == 'FileHandle' or owner == 'filehandle'):
            module = 'fs/promises'
        elif base == 'zlib' and not owner and entry['name'].startswith(('compress', 'decompress')):
            module = 'zlib/iter'
        elif parent:
            module = parent[2]
        if module == 'stream/iter':
            if owner == 'broadcast':
                entry['className'] = 'Broadcast'
            elif owner == 'Stream':
                # Protocol symbols are also individual module exports.
                entry.pop('owner')
                entry['tsType'] = 'unique symbol'
            elif owner in ('Share', 'SyncShare'):
                # Factory objects expose static methods without a constructor.
                entry.pop('className', None)
                entry.pop('static', None)
            if owner in ('Broadcast', 'Share', 'SyncShare'):
                entry['owner'] = f'{module}.{owner}'
        if entry['kind'] == 'class':
            if any(item['kind'] == 'class' and item['name'] == entry['name']
                   for item in modules.get(module, [])):
                continue
            parent = (level, entry['name'], module)
            if module == 'test' or entry['name'] in TYPE_ONLY.get(module, ()):
                entry['typeOnly'] = True
        if ((owner in (module, base, 'util.types') and base != 'test') or
                owner in PREFIX_MODULES or base == 'formats'):
            entry.pop('owner', None)
        if parent and owner == parent[1] and base != 'webcrypto':
            entry['static'] = True
        if base == 'bench' and (owner == 'bench' or entry['name'] == 'describe'):
            target = 'bench' if owner else 'suite'
            original = next(item for item in modules[base] if item['name'] == target)
            entry['parameters'] = original['parameters']
        modules.setdefault(module, []).append(entry)
        if base == 'buffer' and owner == 'buf' and entry['kind'] == 'method':
            alias = re.search(r'also available under the `(\w+)` alias', body)
            if alias:
                signature = entry['signature'].replace(entry['name'], alias[1], 1)
                alternate = dict(entry, name=alias[1], signature=signature, aliasOf=entry['name'])
                alternate.pop('since', None)
                modules[module].append(alternate)
    if base == 'dns':
        for module, shared in resolver_methods.items():
            methods = [e for e in modules[module] if e['name'] in shared and 'className' not in e]
            for entry in methods:
                signature = 'resolver.' + entry['signature'].partition('.')[2]
                modules[module].append(dict(entry, className='Resolver', owner='resolver', signature=signature))
        # Instance-only methods shared by the two classes, such as
        # setLocalAddress(), have no module-level promise variant.
        shared = resolver_methods['dns/promises'] - resolver_methods['dns']
        for entry in modules['dns']:
            if entry.get('className') == 'Resolver' and (entry['kind'] == 'constructor' or entry['name'] in shared):
                modules['dns/promises'].append(entry.copy())


def collect_vfs_methods(entries, title, body):
    # The VFS chapter lists the subset of fs methods that it implements.
    if title == 'Synchronous API':
        methods = body.strip().split('\n\n', 1)[0]
        names = re.findall(r'`(\w+)(?:\([^`]*\))?`', methods)
    else:
        # Ignore qualified namespaces and callback signatures in the prose.
        names = re.findall(r'`(\w+)`', body)
    if not names:
        raise ValueError(f'VirtualFileSystem: missing {title} methods')
    if title == 'Promise API':
        keys = ' | '.join(f"'{name}'" for name in names)
        fields = {'promises': f"Pick<typeof import('node:fs/promises'), {keys}>"}
    else:
        fields = {name: f"typeof import('node:fs').{name}" for name in names}
    for name, ts_type in fields.items():
        entries.append({'className': 'VirtualFileSystem', 'name': name, 'kind': 'property',
                        'signature': f'vfs.{name}', 'type': 'Object', 'tsType': ts_type})


def collect_test_shorthands(entries):
    # All four names share the same shorthands. expectFailure is described
    # in the examples and options rather than under its own heading.
    methods = {(e.get('owner'), e['name']): e for e in entries
               if e['kind'] == 'method' and 'className' not in e}
    keywords = [name for owner, name in methods if owner == 'suite']
    if 'expectFailure' not in keywords:
        keywords.append('expectFailure')
    for (owner, name), function in methods.items():
        if owner:
            continue
        alias = re.match(r'Alias for \[`(\w+)\(\)`\]', function.get('summary', ''))
        target = alias[1] if alias else name
        if target not in ('test', 'suite'):
            continue
        original = methods[None, target]
        fields = {key: original[key] for key in ('parameters', 'returns', 'resolves') if key in original}
        if alias:
            function.update(fields, aliasOf=target)
        for keyword in keywords:
            member = methods.get((name, keyword))
            if member is None:
                signature = original['signature'].replace(target, f'{name}.{keyword}', 1)
                member = {'kind': 'method', 'name': keyword, 'owner': name, 'signature': signature}
                entries.append(member)
            member.update(fields)


def link_modules(modules):
    # Documented signatures are shared by several exports. Describe these
    # relationships independently of how lib/ implements them. The runtime
    # tests check the module exports and prototype chains against Node.js.
    reporters = {'bench': ('json', 'spec'), 'test': ('dot', 'junit', 'spec', 'tap', 'lcov', 'tree')}
    for module, names in reporters.items():
        modules[module + '/reporters'] = [
            {'name': name, 'kind': 'property', 'signature': 'reporters.' + name, 'type': 'Function'}
            for name in names
        ]
    collect_test_shorthands(modules['test'])

    # The promise API replaces Session and re-exports everything else.
    for entry in modules['inspector']:
        if entry.get('className', entry['name']) == 'Session':
            continue
        entry = entry.copy()
        if 'owner' in entry:
            entry['owner'] = entry['owner'].replace('inspector.', 'inspector/promises.')
        modules['inspector/promises'].append(entry)
    shared = {'isIP', 'isIPv4', 'isIPv6', 'BlockList', 'SocketAddress'}
    modules['net/promises'].extend(e for e in modules['net'] if e.get('className', e['name']) in shared)

    for name in ('Database', 'Statement'):
        modules['sqlite'].append({'name': name + 'Sync', 'kind': 'property', 'signature': f'sqlite.{name}Sync',
                                  'aliasOf': name})
    for entry in modules['child_process']:
        if entry['name'] in ('exec', 'execFile'):
            entry['customPromisify'] = True
        elif entry['name'] == 'spawnSync':
            for field in entry.get('returnProperties', []):
                if field['name'] == 'error':
                    field['optional'] = True

    # These constructors are exported without a separate class heading.
    constructors = {'http': ('CloseEvent', 'MessageEvent'), 'tls': ('SecureContext',),
                    'url': ('Url',), 'stream': ('Stream',)}
    for module, names in constructors.items():
        for name in names:
            if not any(e['kind'] == 'class' and e['name'] == name for e in modules[module]):
                signature = name if module == 'url' else f'{module}.{name}'
                modules[module].append({'name': name, 'kind': 'class', 'signature': signature})
    for module in ('module', 'stream'):
        for entry in modules[module]:
            if entry['kind'] == 'class' and entry['name'] == module.capitalize():
                entry['moduleExports'] = True
    for entry in modules['worker_threads']:
        if entry['kind'] == 'class' and entry['name'] == 'MessagePort':
            entry['extends'] = 'events.NodeEventTarget'

    streams = modules['stream']
    parents = {'Stream': 'EventEmitter', 'Writable': 'Stream', 'Readable': 'Stream',
               'Duplex': 'Readable', 'Transform': 'Duplex'}
    for entry in streams:
        if entry['kind'] == 'class' and entry['name'] in parents:
            entry.setdefault('extends', parents[entry['name']])
    for method in streams:
        if method['name'] == 'isDisturbed' and method.get('className') == 'Readable':
            alias = {k: v for k, v in method.items() if k not in ('className', 'static', 'owner')}
            alias['signature'] = method['signature'].replace('stream.Readable.', 'stream.')
            streams.append(alias)
            break


def declarations(source, modules):
    names = {}
    classes = {}
    for module, body in source.items():
        documented = {e['name'] for e in modules.get(module, []) if e['kind'] == 'class'}

        def collect_members(match):
            kind, name, members = match.groups()
            key = f'{module}.{name}'
            names.setdefault(key, []).extend(re.findall(
                r'^    (?:readonly )?((?:static )?(?:\w+|\[Symbol\.\w+\]))\??:', members, re.M))
            if kind == 'class' and name in documented:
                # Reopen the class during rendering so static members and
                # constructors can be added alongside the typed signatures.
                classes[key] = match[0].removesuffix('  }\n')
                return ''
            return match[0]

        body = re.sub(r'^  (class|interface) (\w+)[^\n]*?\{\n(.*?)^  \}\n', collect_members, body,
                      flags=re.M | re.S)
        source[module] = body
        # Functions merge as overloads. A supplementary signature must not
        # hide the parameter list or documentation of a public method.
        names[module] = re.findall(r'^  (?:class|const|type) (\w+)', body, re.M)
    return names, classes


def buffer_encodings(page):
    source = page.read_text(encoding='utf-8')
    section = source.split('## Buffers and character encodings\n', 1)[1].split('\n## ', 1)[0]
    encodings = []
    for label in re.findall(r"^\* (`'[^\n]+?`\)?): ", section, re.M):
        encodings.extend(re.findall(r"`('[a-z0-9-]+')`", label))
    return 'type BufferEncoding = ' + ' | '.join(encodings) + ';\n'


def resolve_global_aliases(modules):
    # globals.md links to the signatures in the CommonJS, timers and
    # buffer chapters. Keep the version at which a global was introduced.
    targets = {entry['name']: entry for entry in modules.pop('modules')}
    for module in ('timers', 'buffer'):
        for entry in modules[module]:
            if entry['kind'] == 'method' and 'className' not in entry and 'owner' not in entry:
                targets[entry['name']] = entry
    for entry in modules['globals']:
        target = targets.get(entry['name'])
        if not target or 'className' in entry or 'type' in entry or 'returns' in entry:
            continue
        if 'since' in entry:
            target = dict(target, since=entry['since'])
        entry.update(target)
        entry['signature'] = entry['signature'].removeprefix('buffer.')


def type_references(path, modules):
    # A documentation page can cover several modules. Only use a link when
    # the class really exists in one of them (e.g. FileHandle in fs/promises).
    classes = {module: {e['name'] for e in entries if e['kind'] == 'class'}
               for module, entries in modules.items()}
    references = {}
    for name, link in json.loads(path.read_text(encoding='utf-8')).items():
        page = link.partition('.html#')[0]
        module = 'crypto' if page == 'webcrypto' else PAGE_MODULES.get(page, page)
        for target in (module, module + '/promises'):
            if name in classes.get(target, ()):
                references[name] = target
                break
    return references


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser()
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument('--inputs', action='store_true')
    action.add_argument('output', nargs='?', type=Path)
    args = parser.parse_args()
    pages = sorted((root / 'doc/api').glob('*.md'))
    type_map = root / 'doc/type-map.json'
    fetch_path = root / 'typings/undici.d.ts'
    declarations_path = root / 'typings/public.d.ts'
    overloads_path = root / 'typings/overloads.json'
    type_inputs = [type_map, fetch_path, declarations_path, overloads_path]
    for path in type_inputs:
        if not path.is_file():
            raise FileNotFoundError(f'Missing built-in API input: {path}')
    # A glob still matches when just one chapter has gone missing.
    index = (root / 'doc/api/index.md').read_text(encoding='utf-8')
    for chapter in re.findall(r'\]\(([\w.-]+\.md)\)', index):
        if not (root / 'doc/api' / chapter).is_file():
            raise FileNotFoundError(f'Missing built-in API input: doc/api/{chapter}')
    if args.inputs:
        for path in [*pages, *type_inputs]:
            print(path.relative_to(root).as_posix())
        return
    modules = {}
    overloads = json.loads(overloads_path.read_text(encoding='utf-8'), object_pairs_hook=unique_keys)
    for page in pages:
        signatures = overloads.pop(page.name, {})
        try:
            collect(page, modules, signatures)
        except ValueError as error:
            raise ValueError(f'doc/api/{page.name}: {error}') from error
        if signatures:
            raise ValueError(f'{page.name}: unmatched overloads: {list(signatures)}')
    if overloads:
        raise ValueError(f'Unknown overload pages: {list(overloads)}')
    link_modules(modules)
    resolve_global_aliases(modules)
    # Web Crypto exposes three global classes. The other documented
    # "classes" are dictionaries, with no corresponding runtime constructor.
    globals_ = {e['name'] for e in modules['globals'] if e['kind'] == 'class'}
    for entry in modules.pop('webcrypto'):
        if entry.get('className') in globals_:
            modules['globals'].append(entry)
        elif entry['kind'] == 'class' and entry['name'] not in globals_:
            modules['crypto'].append(dict(entry, typeOnly=True))
        elif entry.get('className'):
            if entry.get('type', '').endswith('|undefined'):
                entry['optional'] = True
            modules['crypto'].append(entry)
    references = type_references(type_map, modules)
    source = declarations_path.read_text(encoding='utf-8')
    globals_source = source.partition('declare module ')[0]
    overrides = dict(re.findall(r"^declare module 'node:([^']+)' \{\n(.*?)^\}", source, re.M | re.S))
    names, classes = declarations(overrides, modules)
    process = re.search(r'^  interface ProcessProperties \{.*?^  \}', globals_source, re.M | re.S)
    names['process'] = re.findall(r'^    (?:readonly )?(\w+)\??:', process[0], re.M)
    globals_source += buffer_encodings(next(page for page in pages if page.name == 'buffer.md'))
    globals_source += fetch_path.read_text(encoding='utf-8')
    payload = {'modules': modules, 'references': references, 'globalDeclarations': globals_source, 'overrides': overrides,
               'declared': names, 'classes': classes}
    data = json.dumps(payload, separators=(',', ':')).encode('ascii')
    compressed = zlib.compress(data, zlib.Z_BEST_COMPRESSION)
    lines = [f'constexpr size_t kBuiltinApiSize = {len(data)};',
             'constexpr unsigned char kBuiltinApi[] = {']
    lines.extend('  ' + ', '.join(map(str, compressed[offset:offset + 20])) + ','
                 for offset in range(0, len(compressed), 20))
    lines.append('};')
    header = '\n'.join(lines) + '\n'
    if not args.output.exists() or args.output.read_text(encoding='ascii') != header:
        args.output.write_text(header, encoding='ascii')


if __name__ == '__main__':
    main()
