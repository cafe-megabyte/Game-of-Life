#import <Foundation/Foundation.h>

// Post-link rewrite for the threaded engine variant (plan 5.1).
//
// The XCC linker writes a module with its own unshared memory and active data
// segments. Threads need every instance to share one imported memory, and the
// constant data must be copied into it exactly once. This tool rewrites:
//
//   - the memory section becomes an import `env.memory`, shared (flag 0x03),
//     with the linker's minimum and a declared maximum of 65536 pages;
//   - every active data segment becomes passive, and a DataCount section is
//     added (memory.init and data.drop require it);
//   - a new exported function `init_memory()` copies the segments once,
//     guarded by an atomic flag at address 0 (the runtime header word);
//   - the global `__stack_pointer` is exported as a mutable global, so each
//     worker instance can point it at its own stack region.
//
// Atomic opcodes (0xFE prefix) and bulk-memory opcodes (0xFC prefix) in the
// code section are passed through unchanged: only whole sections are rebuilt.
//
// Usage: wasm-threads INPUT OUTPUT
//
// init_memory() returns 1 in the instance that copied the data and 0 in every
// later instance. A caller that finds the copy in progress waits on the flag.

enum { SEC_CUSTOM = 0, SEC_TYPE = 1, SEC_IMPORT = 2, SEC_FUNCTION = 3, SEC_TABLE = 4, SEC_MEMORY = 5,
    SEC_GLOBAL = 6, SEC_EXPORT = 7, SEC_START = 8, SEC_ELEM = 9, SEC_CODE = 10, SEC_DATA = 11,
    SEC_DATACOUNT = 12, SEC_TAG = 13 };

static void fail(NSString *message) {
    fprintf(stderr, "wasm-threads: %s\n", message.UTF8String);
    exit(1);
}

typedef struct { const uint8_t *p, *end; } Reader;

static uint64_t uleb(Reader *r) {
    uint64_t value = 0; unsigned shift = 0;
    for (;;) {
        if (r->p >= r->end) fail(@"Truncated LEB128 value.");
        uint8_t byte = *r->p++;
        value |= (uint64_t)(byte & 0x7f) << shift;
        if (!(byte & 0x80)) return value;
        shift += 7;
        if (shift > 63) fail(@"LEB128 value too large.");
    }
}
static int64_t sleb(Reader *r) {
    int64_t value = 0; unsigned shift = 0; uint8_t byte;
    do {
        if (r->p >= r->end) fail(@"Truncated LEB128 value.");
        byte = *r->p++;
        value |= (int64_t)(byte & 0x7f) << shift;
        shift += 7;
    } while (byte & 0x80);
    if (shift < 64 && (byte & 0x40)) value |= -((int64_t)1 << shift);
    return value;
}
static uint8_t byte(Reader *r) {
    if (r->p >= r->end) fail(@"Truncated module.");
    return *r->p++;
}
static void skip(Reader *r, uint64_t count) {
    if ((uint64_t)(r->end - r->p) < count) fail(@"Truncated module.");
    r->p += count;
}
static NSString *name(Reader *r) {
    uint64_t length = uleb(r);
    const uint8_t *start = r->p; skip(r, length);
    return [[NSString alloc] initWithBytes:start length:length encoding:NSUTF8StringEncoding] ?: @"";
}

static void putUleb(NSMutableData *d, uint64_t value) {
    do {
        uint8_t b = value & 0x7f; value >>= 7;
        if (value) b |= 0x80;
        [d appendBytes:&b length:1];
    } while (value);
}
static void putSleb(NSMutableData *d, int64_t value) {
    for (;;) {
        uint8_t b = value & 0x7f; value >>= 7;
        BOOL done = (value == 0 && !(b & 0x40)) || (value == -1 && (b & 0x40));
        if (!done) b |= 0x80;
        [d appendBytes:&b length:1];
        if (done) return;
    }
}
static void put(NSMutableData *d, const uint8_t *bytes, size_t count) { [d appendBytes:bytes length:count]; }
static void putByte(NSMutableData *d, uint8_t b) { [d appendBytes:&b length:1]; }
static void putName(NSMutableData *d, NSString *s) {
    NSData *utf8 = [s dataUsingEncoding:NSUTF8StringEncoding];
    putUleb(d, utf8.length); [d appendData:utf8];
}
static void putSection(NSMutableData *out, uint8_t sid, NSData *payload) {
    putByte(out, sid); putUleb(out, payload.length); [out appendData:payload];
}

typedef struct { uint8_t sid; const uint8_t *payload; uint64_t size; } Section;
typedef struct { uint32_t offset; const uint8_t *bytes; uint64_t size; } Segment;

// Order of known sections in a valid module; DataCount sits before Code.
static int rank(uint8_t sid) {
    static const int order[] = {
        [SEC_TYPE] = 1, [SEC_IMPORT] = 2, [SEC_FUNCTION] = 3, [SEC_TABLE] = 4, [SEC_MEMORY] = 5,
        [SEC_TAG] = 6, [SEC_GLOBAL] = 7, [SEC_EXPORT] = 8, [SEC_START] = 9, [SEC_ELEM] = 10,
        [SEC_DATACOUNT] = 11, [SEC_CODE] = 12, [SEC_DATA] = 13 };
    return sid <= SEC_TAG ? order[sid] : 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 3) { fprintf(stderr, "Usage: wasm-threads INPUT OUTPUT\n"); return 2; }
        NSData *input = [NSData dataWithContentsOfFile:@(argv[1])];
        if (!input || input.length < 8) fail(@"Cannot read the input module.");
        const uint8_t *bytes = input.bytes;
        static const uint8_t header[8] = {0, 'a', 's', 'm', 1, 0, 0, 0};
        if (memcmp(bytes, header, 8)) fail(@"Not a WebAssembly module (version 1).");

        Reader r = {bytes + 8, bytes + input.length};
        Section sections[64]; unsigned sectionCount = 0;
        while (r.p < r.end) {
            if (sectionCount == 64) fail(@"Too many sections.");
            Section s; s.sid = byte(&r); s.size = uleb(&r); s.payload = r.p; skip(&r, s.size);
            if (s.sid == SEC_DATACOUNT) fail(@"The module already has a DataCount section.");
            sections[sectionCount++] = s;
        }
        const Section *find[14] = {0};
        for (unsigned i = 0; i < sectionCount; ++i)
            if (sections[i].sid != SEC_CUSTOM && sections[i].sid <= SEC_TAG) find[sections[i].sid] = &sections[i];
        if (!find[SEC_MEMORY]) fail(@"The module has no memory section.");
        if (!find[SEC_CODE] || !find[SEC_FUNCTION] || !find[SEC_TYPE]) fail(@"The module has no code.");

        // Memory: exactly one, no maximum, unshared.
        Reader m = {find[SEC_MEMORY]->payload, find[SEC_MEMORY]->payload + find[SEC_MEMORY]->size};
        if (uleb(&m) != 1) fail(@"Expected exactly one memory.");
        uint64_t limitsFlag = uleb(&m), minimumPages = uleb(&m);
        if (limitsFlag != 0) fail(@"Expected unshared memory without a maximum.");

        // Types: find or append () -> ().
        Reader t = {find[SEC_TYPE]->payload, find[SEC_TYPE]->payload + find[SEC_TYPE]->size};
        uint64_t typeCount = uleb(&t), voidType = UINT64_MAX;
        for (uint64_t i = 0; i < typeCount; ++i) {
            if (byte(&t) != 0x60) fail(@"Unsupported type form.");
            uint64_t params = uleb(&t); skip(&t, params);
            uint64_t results = uleb(&t); skip(&t, results);
            if (!params && !results && voidType == UINT64_MAX) voidType = i;
        }
        // init_memory returns i32, so it needs () -> i32.
        Reader t2 = {find[SEC_TYPE]->payload, find[SEC_TYPE]->payload + find[SEC_TYPE]->size};
        uleb(&t2);
        uint64_t initType = UINT64_MAX;
        for (uint64_t i = 0; i < typeCount; ++i) {
            byte(&t2);
            uint64_t params = uleb(&t2); skip(&t2, params);
            uint64_t results = uleb(&t2);
            const uint8_t *result = t2.p; skip(&t2, results);
            if (!params && results == 1 && result[0] == 0x7f && initType == UINT64_MAX) initType = i;
        }
        (void)voidType;
        NSMutableData *types = [NSMutableData data];
        if (initType == UINT64_MAX) {
            initType = typeCount;
            putUleb(types, typeCount + 1);
            Reader body = {find[SEC_TYPE]->payload, find[SEC_TYPE]->payload + find[SEC_TYPE]->size};
            uleb(&body);
            put(types, body.p, body.end - body.p);
            static const uint8_t initSig[] = {0x60, 0x00, 0x01, 0x7f};
            put(types, initSig, sizeof initSig);
        } else {
            [types appendBytes:find[SEC_TYPE]->payload length:find[SEC_TYPE]->size];
        }

        // Imports: count functions (they come before defined functions) and
        // globals (they come before defined globals); add the shared memory.
        uint64_t importFunctions = 0, importGlobals = 0, importCount = 0;
        NSMutableData *imports = [NSMutableData data];
        NSMutableData *importBody = [NSMutableData data];
        if (find[SEC_IMPORT]) {
            Reader im = {find[SEC_IMPORT]->payload, find[SEC_IMPORT]->payload + find[SEC_IMPORT]->size};
            importCount = uleb(&im);
            const uint8_t *start = im.p;
            for (uint64_t i = 0; i < importCount; ++i) {
                name(&im); name(&im);
                uint8_t kind = byte(&im);
                switch (kind) {
                case 0: uleb(&im); ++importFunctions; break;
                case 1: byte(&im); { uint64_t f = uleb(&im); uleb(&im); if (f & 1) uleb(&im); } break;
                case 2: fail(@"The module already imports a memory.");
                case 3: byte(&im); byte(&im); ++importGlobals; break;
                case 4: byte(&im); uleb(&im); break;
                default: fail(@"Unknown import kind.");
                }
            }
            put(importBody, start, im.p - start);
        }
        putName(importBody, @"env"); putName(importBody, @"memory");
        putByte(importBody, 0x02); putByte(importBody, 0x03);
        putUleb(importBody, minimumPages); putUleb(importBody, 65536);
        putUleb(imports, importCount + 1); [imports appendData:importBody];

        // Functions: append the new function's type.
        Reader f = {find[SEC_FUNCTION]->payload, find[SEC_FUNCTION]->payload + find[SEC_FUNCTION]->size};
        uint64_t definedFunctions = uleb(&f);
        NSMutableData *functions = [NSMutableData data];
        putUleb(functions, definedFunctions + 1);
        put(functions, f.p, f.end - f.p);
        putUleb(functions, initType);
        uint64_t initIndex = importFunctions + definedFunctions;

        // Data: read active segments.
        Segment segments[4096]; uint64_t segmentCount = 0;
        if (find[SEC_DATA]) {
            Reader d = {find[SEC_DATA]->payload, find[SEC_DATA]->payload + find[SEC_DATA]->size};
            segmentCount = uleb(&d);
            if (segmentCount > 4096) fail(@"Too many data segments.");
            for (uint64_t i = 0; i < segmentCount; ++i) {
                uint64_t flags = uleb(&d);
                if (flags != 0) fail(@"Expected only active data segments for memory 0.");
                if (byte(&d) != 0x41) fail(@"Expected an i32.const data offset.");
                int64_t offset = sleb(&d);
                if (byte(&d) != 0x0b) fail(@"Expected the end of a data offset expression.");
                if (offset < 16) fail(@"A data segment overlaps the runtime header at address 0.");
                segments[i].offset = (uint32_t)offset;
                segments[i].size = uleb(&d);
                segments[i].bytes = d.p; skip(&d, segments[i].size);
            }
        }
        NSMutableData *data = [NSMutableData data];
        putUleb(data, segmentCount);
        for (uint64_t i = 0; i < segmentCount; ++i) {
            putByte(data, 0x01);
            putUleb(data, segments[i].size);
            put(data, segments[i].bytes, segments[i].size);
        }
        NSMutableData *dataCount = [NSMutableData data];
        putUleb(dataCount, segmentCount);

        // Code: append the body of init_memory.
        //   if (cmpxchg(header[0], 0, 1) == 0) {
        //     memory.init every segment; data.drop it;
        //     atomic.store(header[0], 2); notify(header[0], all); return 1;
        //   }
        //   loop { if (atomic.load(header[0]) == 2) return 0; wait32(header[0], 1, -1); }
        NSMutableData *body = [NSMutableData data];
        putByte(body, 0x00); // no locals
        static const uint8_t casStart[] = {
            0x02, 0x40,                         // block
            0x41, 0x00, 0x41, 0x00, 0x41, 0x01, // i32.const 0, 0, 1
            0xfe, 0x48, 0x02, 0x00,             // i32.atomic.rmw.cmpxchg align=4
            0x0d, 0x00 };                       // br_if 0 (already started)
        put(body, casStart, sizeof casStart);
        for (uint64_t i = 0; i < segmentCount; ++i) {
            putByte(body, 0x41); putSleb(body, (int32_t)segments[i].offset);
            putByte(body, 0x41); putSleb(body, 0);
            putByte(body, 0x41); putSleb(body, (int32_t)segments[i].size);
            putByte(body, 0xfc); putUleb(body, 8); putUleb(body, i); putByte(body, 0x00); // memory.init i
            putByte(body, 0xfc); putUleb(body, 9); putUleb(body, i);                      // data.drop i
        }
        static const uint8_t finish[] = {
            0x41, 0x00, 0x41, 0x02, 0xfe, 0x17, 0x02, 0x00,       // i32.atomic.store [0] = 2
            0x41, 0x00, 0x41, 0x7f, 0xfe, 0x00, 0x02, 0x00, 0x1a, // memory.atomic.notify [0], all; drop
            0x41, 0x01, 0x0f,                                     // return 1
            0x0b,                                                 // end block
            0x03, 0x40,                                           // loop
            0x41, 0x00, 0xfe, 0x10, 0x02, 0x00,                   // i32.atomic.load [0]
            0x41, 0x02, 0x46, 0x04, 0x40,                         // i32.eq 2; if
            0x41, 0x00, 0x0f,                                     // return 0
            0x0b,                                                 // end if
            0x41, 0x00, 0x41, 0x01, 0x42, 0x7f,                   // addr 0, expected 1, timeout -1
            0xfe, 0x01, 0x02, 0x00, 0x1a,                         // memory.atomic.wait32; drop
            0x0c, 0x00,                                           // br 0 (loop)
            0x0b,                                                 // end loop
            0x00,                                                 // unreachable
            0x0b };                                               // end function
        put(body, finish, sizeof finish);
        Reader c = {find[SEC_CODE]->payload, find[SEC_CODE]->payload + find[SEC_CODE]->size};
        uint64_t codeCount = uleb(&c);
        if (codeCount != definedFunctions) fail(@"Function and code counts differ.");
        NSMutableData *code = [NSMutableData data];
        putUleb(code, codeCount + 1);
        put(code, c.p, c.end - c.p);
        putUleb(code, body.length); [code appendData:body];

        // Globals: find __stack_pointer through the export or name section.
        // XCC defines it as the first mutable i32 global when the stack is used;
        // the export list below must name it explicitly (`-e __stack_pointer`
        // is not accepted by the linker for globals it synthesizes), so look it
        // up in the name section (subsection 7, global names).
        int64_t stackPointer = -1;
        for (unsigned i = 0; i < sectionCount; ++i) {
            if (sections[i].sid != SEC_CUSTOM) continue;
            Reader n = {sections[i].payload, sections[i].payload + sections[i].size};
            if (![name(&n) isEqualToString:@"name"]) continue;
            while (n.p < n.end) {
                uint8_t sub = byte(&n); uint64_t size = uleb(&n);
                Reader s = {n.p, n.p + size}; skip(&n, size);
                if (sub != 7) continue;
                uint64_t count = uleb(&s);
                for (uint64_t k = 0; k < count; ++k) {
                    uint64_t index = uleb(&s);
                    if ([name(&s) isEqualToString:@"__stack_pointer"]) stackPointer = index;
                }
            }
        }
        if (stackPointer < 0 && find[SEC_GLOBAL]) {
            // Fallback: the first defined mutable i32 global.
            Reader g = {find[SEC_GLOBAL]->payload, find[SEC_GLOBAL]->payload + find[SEC_GLOBAL]->size};
            uint64_t count = uleb(&g);
            for (uint64_t k = 0; k < count && stackPointer < 0; ++k) {
                uint8_t type = byte(&g), mutable = byte(&g);
                if (type == 0x7f && mutable == 1) stackPointer = importGlobals + k;
                while (byte(&g) != 0x0b) {}
            }
        }
        if (stackPointer < 0) fail(@"Cannot find __stack_pointer.");

        // Exports: keep the existing ones and add init_memory and __stack_pointer.
        NSMutableData *exports = [NSMutableData data];
        uint64_t exportCount = 0; const uint8_t *exportStart = NULL, *exportEnd = NULL;
        BOOL stackExported = NO;
        if (find[SEC_EXPORT]) {
            Reader e = {find[SEC_EXPORT]->payload, find[SEC_EXPORT]->payload + find[SEC_EXPORT]->size};
            exportCount = uleb(&e); exportStart = e.p;
            for (uint64_t i = 0; i < exportCount; ++i) {
                NSString *exportName = name(&e); byte(&e); uleb(&e);
                if ([exportName isEqualToString:@"init_memory"]) fail(@"init_memory is already exported.");
                if ([exportName isEqualToString:@"__stack_pointer"]) stackExported = YES;
            }
            exportEnd = e.p;
        }
        putUleb(exports, exportCount + 1 + (stackExported ? 0 : 1));
        if (exportStart) put(exports, exportStart, exportEnd - exportStart);
        putName(exports, @"init_memory"); putByte(exports, 0x00); putUleb(exports, initIndex);
        if (!stackExported) { putName(exports, @"__stack_pointer"); putByte(exports, 0x03); putUleb(exports, stackPointer); }

        // Reassemble in canonical order.
        NSMutableData *out = [NSMutableData dataWithBytes:header length:8];
        NSData *replacement[14] = {0};
        replacement[SEC_TYPE] = types; replacement[SEC_IMPORT] = imports; replacement[SEC_FUNCTION] = functions;
        replacement[SEC_EXPORT] = exports; replacement[SEC_CODE] = code; replacement[SEC_DATA] = data;
        replacement[SEC_DATACOUNT] = dataCount;
        BOOL written[14] = {0};
        int lastRank = 0;
        for (unsigned i = 0; i < sectionCount; ++i) {
            uint8_t sid = sections[i].sid;
            if (sid == SEC_CUSTOM || sid > SEC_TAG) {
                putSection(out, sid, [NSData dataWithBytesNoCopy:(void *)sections[i].payload length:sections[i].size freeWhenDone:NO]);
                continue;
            }
            int current = rank(sid);
            if (current < lastRank) fail(@"Sections are out of order.");
            // Emit replacement sections that belong before this one but were absent.
            for (uint8_t extra = 1; extra <= SEC_TAG; ++extra)
                if (replacement[extra] && !written[extra] && !find[extra] && rank(extra) < current) {
                    putSection(out, extra, replacement[extra]); written[extra] = YES;
                }
            if (sid == SEC_MEMORY) { lastRank = current; continue; }
            if (replacement[sid]) { putSection(out, sid, replacement[sid]); written[sid] = YES; }
            else putSection(out, sid, [NSData dataWithBytesNoCopy:(void *)sections[i].payload length:sections[i].size freeWhenDone:NO]);
            lastRank = current;
        }
        // Sections that were absent and rank after every existing one (Data).
        for (int wanted = lastRank + 1; wanted <= rank(SEC_DATA); ++wanted)
            for (uint8_t extra = 1; extra <= SEC_TAG; ++extra)
                if (rank(extra) == wanted && replacement[extra] && !written[extra]) {
                    putSection(out, extra, replacement[extra]); written[extra] = YES;
                }
        for (uint8_t extra = 1; extra <= SEC_TAG; ++extra)
            if (replacement[extra] && !written[extra]) fail(@"A required section could not be placed.");
        if (![out writeToFile:@(argv[2]) options:0 error:nil]) fail(@"Cannot write the output module.");
    }
    return 0;
}
