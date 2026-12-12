// Catalog packer (plan 8). Reads the vendored conwaylife.com pattern archive
// and the LifeWiki page export, keeps exactly the patterns whose rule the core
// accepts (core/rules.c is linked natively), and writes:
//   <out>/index.bin     gzip JSON: one entry per pattern
//   <out>/pack-N.bin    gzip JSON: {file: RLE text}, about 1 MB raw each
//   <out>/lexicon.bin   gzip JSON: {page title: text}, from the LifeWiki pages
//   <out>/catalog.json  id, file list with sizes, counts
// plus a plain-text report of dropped patterns. Files use the .bin extension
// so that no web server adds a Content-Encoding header; the app unpacks them
// with DecompressionStream.
//
// Usage: catalog-pack ARCHIVE.zip LIFEWIKI_DIR WORK_DIR OUT_DIR REPORT
#import <Foundation/Foundation.h>
#include <zlib.h>
#include <CommonCrypto/CommonDigest.h>
#include "rules.h"

// build-support/tools/catalog-core.c: the engine core, built natively.
int catalog_core_init(void);
int catalog_core_load(const char *text, size_t length, uint64_t *population, int *detail);

static void fail(NSString *message) { fprintf(stderr, "catalog-pack: %s\n", message.UTF8String); exit(1); }

static NSData *gzip(NSData *input) {
    z_stream z = {0};
    if (deflateInit2(&z, 9, Z_DEFLATED, 15 + 16, 9, Z_DEFAULT_STRATEGY) != Z_OK) fail(@"deflateInit2");
    NSMutableData *out = [NSMutableData dataWithLength:deflateBound(&z, input.length) + 64];
    z.next_in = (Bytef *)input.bytes; z.avail_in = (uInt)input.length;
    z.next_out = out.mutableBytes; z.avail_out = (uInt)out.length;
    if (deflate(&z, Z_FINISH) != Z_STREAM_END) fail(@"deflate");
    out.length = z.total_out;
    deflateEnd(&z);
    return out;
}

static NSData *json(id object) {
    NSError *error = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:object options:NSJSONWritingSortedKeys error:&error];
    if (!data) fail(error.description);
    return data;
}

// ---- Wiki titles and redirects ----

static NSString *normTitle(NSString *title) {
    NSString *t = [[title stringByRemovingPercentEncoding] ?: title stringByReplacingOccurrencesOfString:@"_" withString:@" "];
    t = [t stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    NSRange hash = [t rangeOfString:@"#"];
    if (hash.location != NSNotFound) t = [t substringToIndex:hash.location];
    if (t.length == 0) return t;
    return [[[t substringToIndex:1] uppercaseString] stringByAppendingString:[t substringFromIndex:1]];
}

static NSRegularExpression *rx(NSString *pattern) {
    NSError *error = nil;
    NSRegularExpression *r = [NSRegularExpression regularExpressionWithPattern:pattern
        options:NSRegularExpressionCaseInsensitive | NSRegularExpressionDotMatchesLineSeparators error:&error];
    if (!r) fail(error.description);
    return r;
}

static NSString *sub(NSString *s, NSRegularExpression *r, NSString *template) {
    return [r stringByReplacingMatchesInString:s options:0 range:NSMakeRange(0, s.length) withTemplate:template];
}

// Replaces matches with the block's result, innermost-first patterns repeat
// until nothing changes.
static NSString *subBlock(NSString *s, NSRegularExpression *r, NSString *(^f)(NSTextCheckingResult *, NSString *)) {
    for (;;) {
        NSArray<NSTextCheckingResult *> *matches = [r matchesInString:s options:0 range:NSMakeRange(0, s.length)];
        if (!matches.count) return s;
        NSMutableString *out = [NSMutableString string];
        NSUInteger at = 0;
        for (NSTextCheckingResult *m in matches) {
            [out appendString:[s substringWithRange:NSMakeRange(at, m.range.location - at)]];
            [out appendString:f(m, s)];
            at = NSMaxRange(m.range);
        }
        [out appendString:[s substringFromIndex:at]];
        if ([out isEqualToString:s]) return s;
        s = out;
    }
}

static NSString *group(NSTextCheckingResult *m, NSString *s, NSUInteger i) {
    NSRange r = [m rangeAtIndex:i];
    return r.location == NSNotFound ? @"" : [s substringWithRange:r];
}

static NSString *decodeEntities(NSString *s) {
    static NSDictionary *named;
    if (!named) named = @{@"nbsp": @"\u00a0", @"mdash": @"\u2014", @"ndash": @"\u2013", @"times": @"\u00d7",
        @"hellip": @"\u2026", @"rarr": @"\u2192", @"larr": @"\u2190", @"minus": @"\u2212", @"ldquo": @"\u201c",
        @"rdquo": @"\u201d", @"lsquo": @"\u2018", @"rsquo": @"\u2019", @"quot": @"\"", @"lt": @"<", @"gt": @">",
        @"amp": @"&", @"deg": @"\u00b0", @"le": @"\u2264", @"ge": @"\u2265", @"asymp": @"\u2248", @"infin": @"\u221e",
        @"middot": @"\u00b7", @"frac12": @"\u00bd", @"prime": @"\u2032", @"apos": @"'", @"phi": @"\u03c6",
        @"pi": @"\u03c0", @"lfloor": @"\u230a", @"rfloor": @"\u230b", @"lceil": @"\u2308", @"rceil": @"\u2309", @"theta": @"\u03b8"};
    static NSRegularExpression *entity;
    if (!entity) entity = rx(@"&(#x?[0-9a-f]+|[a-z0-9]+);");
    return subBlock(s, entity, ^NSString *(NSTextCheckingResult *m, NSString *t) {
        NSString *name = group(m, t, 1);
        if ([name hasPrefix:@"#"]) {
            unsigned value = 0;
            NSScanner *scanner = [NSScanner scannerWithString:[name substringFromIndex:[name hasPrefix:@"#x"] || [name hasPrefix:@"#X"] ? 2 : 1]];
            BOOL ok = [name hasPrefix:@"#x"] || [name hasPrefix:@"#X"] ? [scanner scanHexInt:&value] : [scanner scanInt:(int *)&value];
            if (ok && value > 0 && value < 0x110000) {
                UTF32Char c = value;
                return [[NSString alloc] initWithBytes:&c length:4 encoding:NSUTF32LittleEndianStringEncoding] ?: @"";
            }
            return @"";
        }
        return named[name.lowercaseString] ?: [NSString stringWithFormat:@"&%@;", name];
    });
}

// Wiki text -> the lexicon's small format: paragraphs separated by blank
// lines, "## " headings, "• " list items and links written [[target|label]]
// (target = a normalized page title). The app renders it with DOM text nodes.
static NSString *lexiconText(NSString *wiki) {
    static NSRegularExpression *comment, *refPair, *refSingle, *gallery, *references, *template, *table,
        *link, *nsLabel, *bracket, *extLabel, *extBare, *quotes, *br, *tag, *heading, *spaces, *blank, *magic, *emptyParens;
    if (!comment) {
        comment = rx(@"<!--.*?-->");
        refPair = rx(@"<ref[^>/]*>.*?</ref\\s*>");
        refSingle = rx(@"<ref[^>]*/>");
        gallery = rx(@"<(gallery|references|math|syntaxhighlight|pre|source|timeline|imagemap|div class=\"rle\")[^>]*>.*?</\\1\\s*>");
        references = rx(@"<references[^>]*/>");
        template = rx(@"\\{\\{([^{}]*)\\}\\}");
        table = rx(@"\\{\\|(?:(?!\\{\\|).)*?\\|\\}");
        link = rx(@"\\[\\[([^\\[\\]|:]+)(?:\\|([^\\[\\]]*))?\\]\\]([a-z]*)");
        nsLabel = rx(@"\\[\\[(?!(?:file|image|category|media):)[^\\[\\]|]*:[^\\[\\]|]*\\|([^\\[\\]]*)\\]\\]");
        bracket = rx(@"\\[\\[[^\\[\\]]*\\]\\]");
        extLabel = rx(@"\\[(?:https?:)?//[^\\s\\]]+\\s+([^\\]]+)\\]");
        extBare = rx(@"\\[(?:https?:)?//[^\\s\\]]+\\]");
        quotes = rx(@"'{2,5}");
        br = rx(@"<br\\s*/?>");
        tag = rx(@"</?[a-z][^>]*>");
        heading = rx(@"^(=+)\\s*(.*?)\\s*=+\\s*$");
        spaces = rx(@"[ \\t\\u00a0]{2,}");
        blank = rx(@"\\n{3,}");
        magic = rx(@"__[A-Z]+__");
        emptyParens = rx(@"[ \\t]*\\([ \\t,;]*\\)");
    }
    NSString *s = wiki;
    s = sub(s, comment, @"");
    s = sub(s, refPair, @"");
    s = sub(s, refSingle, @"");
    s = sub(s, gallery, @"");
    s = sub(s, references, @"");
    s = sub(s, magic, @"");
    // Templates, innermost first. A few render text; the rest (infoboxes,
    // quotes, navigation boxes, citations) are dropped.
    s = subBlock(s, template, ^NSString *(NSTextCheckingResult *m, NSString *t) {
        NSArray<NSString *> *parts = [group(m, t, 1) componentsSeparatedByString:@"|"];
        NSString *name = [[parts[0] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet] lowercaseString];
        // Positional and named arguments.
        NSMutableArray<NSString *> *args = [NSMutableArray array];
        NSMutableDictionary<NSString *, NSString *> *named = [NSMutableDictionary dictionary];
        for (NSUInteger i = 1; i < parts.count; ++i) {
            NSString *part = [parts[i] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
            NSRange eq = [part rangeOfString:@"="];
            if (eq.location != NSNotFound && eq.location > 0 && [[part substringToIndex:eq.location] rangeOfString:@" "].location == NSNotFound)
                named[[part substringToIndex:eq.location]] = [part substringFromIndex:eq.location + 1];
            else [args addObject:part];
        }
        NSString *arg = args.count ? args[0] : @"";
        if ([@[@"year", @"c", @"nowrap", @"w", @"rule", @"sic", @"rl", @"filename", @"tt", @"code", @"math"] containsObject:name]) return arg;
        if ([name isEqualToString:@"period"] || [name isEqualToString:@"periods"]) return arg.length ? [@"period-" stringByAppendingString:arg] : @"";
        if ([name isEqualToString:@"gliders"]) return arg.length ? [arg stringByAppendingString:@"-glider"] : @"";
        if ([name isEqualToString:@"cells"] || [name isEqualToString:@"slcells"])
            return named[@"text"] ?: (arg.length ? [arg stringByAppendingString:@" cells"] : @"");
        if ([name isEqualToString:@"as of"]) return arg.length ? [@"as of " stringByAppendingString:arg] : @"";
        if ([name isEqualToString:@"sqrt"]) return [NSString stringWithFormat:@"\u221a(%@)", arg];
        if ([name isEqualToString:@"frac"]) return args.count >= 2 ? [NSString stringWithFormat:@"(%@)/%@", args[0], args[1]] : arg;
        if ([name isEqualToString:@"sup"]) {
            NSDictionary *map = @{@"0": @"\u2070", @"1": @"\u00b9", @"2": @"\u00b2", @"3": @"\u00b3", @"4": @"\u2074", @"5": @"\u2075",
                @"6": @"\u2076", @"7": @"\u2077", @"8": @"\u2078", @"9": @"\u2079", @"n": @"\u207f", @"+": @"\u207a", @"-": @"\u207b"};
            NSMutableString *out = [NSMutableString string];
            for (NSUInteger i = 0; i < arg.length; ++i) {
                NSString *c = map[[arg substringWithRange:NSMakeRange(i, 1)]];
                if (!c) return [@"^" stringByAppendingString:arg];
                [out appendString:c];
            }
            return out;
        }
        if ([name isEqualToString:@"times"] || [name isEqualToString:@"x"]) return @"\u00d7";
        if ([name isEqualToString:@"!"]) return @"|";
        if ([name isEqualToString:@"="]) return @"=";
        return @"";
    });
    s = subBlock(s, table, ^NSString *(NSTextCheckingResult *m, NSString *t) { return @""; });
    s = sub(s, nsLabel, @"$1");
    s = subBlock(s, link, ^NSString *(NSTextCheckingResult *m, NSString *t) {
        NSString *target = normTitle(group(m, t, 1));
        NSString *label = group(m, t, 2);
        if (!label.length) label = [group(m, t, 1) stringByReplacingOccurrencesOfString:@"_" withString:@" "];
        label = [label stringByAppendingString:group(m, t, 3)];
        label = [[label stringByReplacingOccurrencesOfString:@"[" withString:@"("] stringByReplacingOccurrencesOfString:@"]" withString:@")"];
        label = [label stringByReplacingOccurrencesOfString:@"|" withString:@"/"];
        if (!target.length) return label;
        // U+E000 and U+E001 (private use) stand in for the brackets until the rest is clean.
        return [NSString stringWithFormat:@"\uE000%@|%@\uE001", target, label];
    });
    s = subBlock(s, bracket, ^NSString *(NSTextCheckingResult *m, NSString *t) { return @""; });
    s = sub(s, extLabel, @"$1");
    s = sub(s, extBare, @"");
    s = sub(s, quotes, @"");
    s = sub(s, br, @"\n");
    s = sub(s, tag, @"");
    s = decodeEntities(s);
    // Parentheses left empty by removed images or links.
    s = sub(s, emptyParens, @"");
    // Lines: headings, lists, and the sections that only hold references.
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    NSInteger skipLevel = 0;
    for (NSString *raw in [s componentsSeparatedByString:@"\n"]) {
        NSString *line = [raw stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        NSTextCheckingResult *h = [heading firstMatchInString:line options:0 range:NSMakeRange(0, line.length)];
        if (h) {
            NSInteger level = [h rangeAtIndex:1].length;
            if (skipLevel && level > skipLevel) continue;
            skipLevel = 0;
            NSString *title = group(h, line, 2);
            NSString *lower = title.lowercaseString;
            if ([@[@"references", @"external links", @"notes", @"footnotes", @"gallery", @"image gallery", @"images", @"sources"] containsObject:lower]) {
                skipLevel = level; continue;
            }
            [lines addObject:@""];
            [lines addObject:[@"## " stringByAppendingString:title]];
            [lines addObject:@""];
            continue;
        }
        if (skipLevel) continue;
        if ([line hasPrefix:@"|"] || [line hasPrefix:@"!"] || [line hasPrefix:@"{|"] || [line hasPrefix:@"|}"]) continue;
        NSUInteger bullets = 0;
        while (bullets < line.length && [@"*#:;" containsString:[line substringWithRange:NSMakeRange(bullets, 1)]]) ++bullets;
        if (bullets) {
            NSString *rest = [[line substringFromIndex:bullets] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
            if (!rest.length) continue;
            BOOL list = [line characterAtIndex:0] == '*' || [line characterAtIndex:0] == '#';
            [lines addObject:list ? [@"\u2022 " stringByAppendingString:rest] : rest];
            continue;
        }
        [lines addObject:line];
    }
    s = [lines componentsJoinedByString:@"\n"];
    s = sub(s, spaces, @" ");
    s = sub(s, blank, @"\n\n");
    s = [s stringByReplacingOccurrencesOfString:@"[" withString:@"("];
    s = [s stringByReplacingOccurrencesOfString:@"]" withString:@")"];
    s = [s stringByReplacingOccurrencesOfString:@"\uE000" withString:@"[["];
    s = [s stringByReplacingOccurrencesOfString:@"\uE001" withString:@"]]"];
    s = [s stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    // Drop headings left without content (their section was empty).
    NSMutableArray<NSString *> *paragraphs = [NSMutableArray array];
    for (NSString *p in [s componentsSeparatedByString:@"\n\n"]) {
        NSString *t = [p stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (!t.length) continue;
        if (paragraphs.count && [paragraphs.lastObject hasPrefix:@"## "] && [t hasPrefix:@"## "]) [paragraphs removeLastObject];
        [paragraphs addObject:t];
    }
    if (paragraphs.count && [paragraphs.lastObject hasPrefix:@"## "]) [paragraphs removeLastObject];
    return [paragraphs componentsJoinedByString:@"\n\n"];
}

// Plain text of a short infobox value: links become their labels.
static NSString *plainValue(NSString *value) {
    NSString *t = lexiconText(value);
    static NSRegularExpression *marker;
    if (!marker) marker = rx(@"\\[\\[[^|\\]]*\\|([^\\]]*)\\]\\]");
    t = sub(t, marker, @"$1");
    t = [t stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
    return [t stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
}

// The first template of a page: its name and top-level fields.
static NSDictionary *infobox(NSString *wiki, NSString **nameOut) {
    NSString *s = [wiki stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if (![s hasPrefix:@"{{"]) return @{};
    NSUInteger depth = 0, i = 0, end = NSNotFound;
    unichar prev = 0;
    for (i = 0; i < s.length; ++i) {
        unichar c = [s characterAtIndex:i];
        if (c == '{' && prev == '{') { ++depth; c = 0; }
        else if (c == '}' && prev == '}') { if (--depth == 0) { end = i - 1; break; } c = 0; }
        prev = c;
    }
    if (end == NSNotFound) return @{};
    NSString *body = [s substringWithRange:NSMakeRange(2, end - 2)];
    NSMutableArray<NSString *> *parts = [NSMutableArray array];
    NSMutableString *current = [NSMutableString string];
    NSInteger nest = 0;
    for (i = 0; i < body.length; ++i) {
        unichar c = [body characterAtIndex:i];
        if (c == '{' || c == '[') ++nest;
        if (c == '}' || c == ']') --nest;
        if (c == '|' && nest <= 0) { [parts addObject:current]; current = [NSMutableString string]; continue; }
        [current appendFormat:@"%C", c];
    }
    [parts addObject:current];
    *nameOut = [[parts[0] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet] lowercaseString];
    NSMutableDictionary *fields = [NSMutableDictionary dictionary];
    for (NSUInteger k = 1; k < parts.count; ++k) {
        NSRange eq = [parts[k] rangeOfString:@"="];
        if (eq.location == NSNotFound) continue;
        NSString *key = [[[parts[k] substringToIndex:eq.location] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet] lowercaseString];
        NSString *value = [[parts[k] substringFromIndex:eq.location + 1] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (key.length && value.length) fields[key] = value;
    }
    return fields;
}

static NSString *typeFor(NSString *templateName, NSDictionary *fields, NSString *file) {
    if ([file hasSuffix:@"_synth"] || [file hasSuffix:@"synth"]) return @"synthesis";
    NSString *t = [templateName stringByReplacingOccurrencesOfString:@" " withString:@""];
    NSDictionary *map = @{@"oscillator": @"oscillator", @"stilllife": @"stilllife", @"spaceship": @"spaceship",
        @"gun": @"gun", @"puffer": @"puffer", @"rake": @"puffer", @"methuselah": @"methuselah", @"conduit": @"conduit",
        @"reflector": @"reflector", @"crawler": @"spaceship", @"wave": @"other", @"agar": @"agar", @"sawtooth": @"sawtooth",
        @"movingbreeder": @"breeder", @"breeder": @"breeder", @"stilllifecomponent": @"stilllife", @"sparker": @"oscillator",
        @"induction coil": @"stilllife", @"inductioncoil": @"stilllife", @"eater": @"stilllife"};
    if (map[t]) return map[t];
    if ([t isEqualToString:@"pattern"]) {
        NSString *type = [fields[@"type"] lowercaseString] ?: @"";
        for (NSString *key in map) if ([type containsString:key]) return map[key];
    }
    return @"other";
}

// ---- Pattern files ----


static NSDictionary *readPattern(NSString *path, NSString *file, NSString **text, NSString **reason) {
    NSData *data = [NSData dataWithContentsOfFile:path];
    NSString *s = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?:
        [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding];
    if (!s) { *reason = @"unreadable"; return nil; }
    *text = s;
    BOOL cells = [path hasSuffix:@".cells"];
    NSString *name = nil, *author = nil, *ruleText = @"B3/S23", *wiki = nil;
    NSMutableArray *comments = [NSMutableArray array];
    int64_t w = 0, h = 0, rows = 0;
    for (NSString *raw in [s componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]) {
        NSString *line = [raw stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if (!line.length) continue;
        if (cells) {
            if ([line hasPrefix:@"!"]) {
                NSString *c = [[line substringFromIndex:1] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
                if ([c hasPrefix:@"Name:"]) name = [[c substringFromIndex:5] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
                else if ([c hasPrefix:@"Author:"]) author = [[c substringFromIndex:7] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
                else if (c.length) [comments addObject:c];
                continue;
            }
            ++rows; if ((int64_t)line.length > w) w = (int64_t)line.length;
            continue;
        }
        if ([line hasPrefix:@"#"]) {
            NSString *kind = line.length > 1 ? [line substringWithRange:NSMakeRange(1, 1)] : @"";
            NSString *rest = line.length > 2 ? [[line substringFromIndex:2] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet] : @"";
            if ([kind isEqualToString:@"N"]) name = rest;
            else if ([kind isEqualToString:@"O"]) author = rest;
            else if (([kind isEqualToString:@"C"] || [kind isEqualToString:@"c"]) && rest.length) [comments addObject:rest];
            continue;
        }
        if ([line hasPrefix:@"x"]) {
            for (NSString *part in [line componentsSeparatedByString:@","]) {
                NSArray *kv = [part componentsSeparatedByString:@"="];
                if (kv.count != 2) continue;
                NSString *k = [kv[0] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
                NSString *v = [kv[1] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
                if ([k isEqualToString:@"x"]) w = v.longLongValue;
                else if ([k isEqualToString:@"y"]) h = v.longLongValue;
                else if ([k isEqualToString:@"rule"]) ruleText = v;
            }
            break;
        }
    }
    if (cells) h = rows;
    for (NSString *c in comments) {
        NSRange r = [c rangeOfString:@"conwaylife.com/wiki/"];
        if (r.location != NSNotFound) { wiki = normTitle([[c substringFromIndex:NSMaxRange(r)] componentsSeparatedByString:@" "][0]); break; }
    }
    const char *utf8 = ruleText.UTF8String;
    Rule rule;
    int error = rule_parse(utf8, strlen(utf8), &rule);
    if (error != RULE_OK) {
        static NSArray *names;
        if (!names) names = @[@"ok", @"syntax", @"B0", @"not totalistic", @"neighbourhood", @"states", @"topology"];
        *reason = [NSString stringWithFormat:@"rule %@ (%@)", ruleText, error < (int)names.count ? names[error] : @"?"];
        return nil;
    }
    char canonical[64];
    size_t length = rule_format(&rule, canonical, sizeof canonical);
    NSString *ruleOut = [[NSString alloc] initWithBytes:canonical length:length encoding:NSASCIIStringEncoding];
    NSMutableDictionary *entry = [NSMutableDictionary dictionary];
    entry[@"id"] = file;
    // Some files carry their file name as the pattern name.
    if ([name hasSuffix:@".rle"] || [name hasSuffix:@".cells"]) name = name.stringByDeletingPathExtension;
    entry[@"n"] = name.length ? name : file;
    if (author.length) entry[@"a"] = author;
    entry[@"w"] = @(w); entry[@"h"] = @(h);
    if (!rule_is_life(&rule) || rule.topology) entry[@"r"] = ruleOut;
    // The first comment that is not the wiki link describes the pattern.
    for (NSString *c in comments) {
        if ([c containsString:@"conwaylife.com/"] || [c hasPrefix:@"http"]) continue;
        entry[@"c"] = c.length > 200 ? [[c substringToIndex:199] stringByAppendingString:@"\u2026"] : c;
        break;
    }
    if (wiki) entry[@"wiki"] = wiki;
    // The final word: the core's own loader must accept the file.
    NSData *bytes = [s dataUsingEncoding:NSUTF8StringEncoding];
    uint64_t population = 0; int detail = 0;
    int status = catalog_core_load(bytes.bytes, bytes.length, &population, &detail);
    if (status != 0) {
        *reason = status == 13 ? [NSString stringWithFormat:@"rule %@ (core: rule error %d)", ruleText, detail]
            : [NSString stringWithFormat:@"core loader error %d", status];
        return nil;
    }
    entry[@"pop"] = @(population);
    return entry;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 6) fail(@"usage: catalog-pack ARCHIVE.zip LIFEWIKI_DIR WORK_DIR OUT_DIR REPORT");
        NSString *archive = @(argv[1]), *wikiDir = @(argv[2]), *work = @(argv[3]), *outDir = @(argv[4]), *reportPath = @(argv[5]);
        NSFileManager *fm = NSFileManager.defaultManager;
        if (catalog_core_init() != 0) fail(@"engine core init failed");
        [fm removeItemAtPath:work error:nil];
        [fm removeItemAtPath:outDir error:nil];
        [fm createDirectoryAtPath:work withIntermediateDirectories:YES attributes:nil error:nil];
        [fm createDirectoryAtPath:outDir withIntermediateDirectories:YES attributes:nil error:nil];

        NSTask *unzip = [NSTask new];
        unzip.executableURL = [NSURL fileURLWithPath:@"/usr/bin/unzip"];
        unzip.arguments = @[@"-q", @"-o", archive, @"-d", work];
        NSError *error = nil;
        if (![unzip launchAndReturnError:&error]) fail(error.description);
        [unzip waitUntilExit];
        if (unzip.terminationStatus != 0) fail(@"unzip failed");

        // Wiki pages: title -> text, redirects resolved.
        NSMutableDictionary<NSString *, NSString *> *pages = [NSMutableDictionary dictionary];
        NSMutableDictionary<NSString *, NSString *> *redirects = [NSMutableDictionary dictionary];
        NSRegularExpression *redirect = rx(@"^\\s*#redirect\\s*\\[\\[([^\\]|]+)");
        for (NSString *name in [[fm contentsOfDirectoryAtPath:wikiDir error:nil] sortedArrayUsingSelector:@selector(compare:)]) {
            if (![name hasPrefix:@"pages-"] || ![name hasSuffix:@".xml"]) continue;
            NSData *data = [NSData dataWithContentsOfFile:[wikiDir stringByAppendingPathComponent:name]];
            NSXMLDocument *doc = [[NSXMLDocument alloc] initWithData:data options:0 error:&error];
            if (!doc) fail(error.description);
            for (NSXMLElement *page in [doc nodesForXPath:@"//*[local-name()='page']" error:nil]) {
                NSString *title = [[page nodesForXPath:@"./*[local-name()='title']" error:nil].firstObject stringValue];
                NSString *text = [[page nodesForXPath:@"./*[local-name()='revision']/*[local-name()='text']" error:nil].firstObject stringValue] ?: @"";
                if (!title) continue;
                title = normTitle(title);
                NSTextCheckingResult *m = [redirect firstMatchInString:text options:0 range:NSMakeRange(0, text.length)];
                if (m) redirects[title] = normTitle(group(m, text, 1));
                else pages[title] = text;
            }
        }
        NSString *(^resolve)(NSString *) = ^NSString *(NSString *title) {
            for (int hops = 0; title && hops < 5 && !pages[title]; ++hops) title = redirects[title];
            return pages[title] ? title : nil;
        };
        // pname -> page, from the infoboxes.
        NSMutableDictionary<NSString *, NSString *> *byPname = [NSMutableDictionary dictionary];
        NSMutableDictionary<NSString *, NSDictionary *> *boxes = [NSMutableDictionary dictionary];
        NSMutableDictionary<NSString *, NSString *> *boxNames = [NSMutableDictionary dictionary];
        for (NSString *title in pages) {
            NSString *boxName = @"";
            NSDictionary *fields = infobox(pages[title], &boxName);
            boxes[title] = fields; boxNames[title] = boxName;
            NSString *pname = [fields[@"pname"] lowercaseString];
            if (pname.length && !byPname[pname]) byPname[pname] = title;
        }

        // Patterns: every .rle, and .cells files without an .rle twin.
        NSMutableArray<NSDictionary *> *entries = [NSMutableArray array];
        NSMutableDictionary<NSString *, NSString *> *texts = [NSMutableDictionary dictionary];
        NSMutableArray<NSString *> *dropped = [NSMutableArray array];
        NSArray *files = [[fm contentsOfDirectoryAtPath:work error:nil] sortedArrayUsingSelector:@selector(compare:)];
        NSSet *rleNames = [NSSet setWithArray:[[files filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF ENDSWITH '.rle'"]] valueForKey:@"stringByDeletingPathExtension"]];
        NSMutableSet<NSString *> *usedPages = [NSMutableSet set];
        for (NSString *name in files) {
            BOOL rle = [name hasSuffix:@".rle"], cells = [name hasSuffix:@".cells"];
            if (!rle && !cells) continue;
            NSString *base = name.stringByDeletingPathExtension;
            if (cells && [rleNames containsObject:base]) continue;
            NSString *text = nil, *reason = nil;
            NSDictionary *parsed = readPattern([work stringByAppendingPathComponent:name], base, &text, &reason);
            if (!parsed) { [dropped addObject:[NSString stringWithFormat:@"%@: %@", name, reason]]; continue; }
            NSMutableDictionary *entry = [parsed mutableCopy];
            entry[@"f"] = name;
            NSString *page = parsed[@"wiki"] ? resolve(parsed[@"wiki"]) : nil;
            NSString *stem = [base hasSuffix:@"_synth"] ? [base substringToIndex:base.length - 6] : base;
            if (!page) page = byPname[stem.lowercaseString];
            [entry removeObjectForKey:@"wiki"];
            NSDictionary *box = page ? boxes[page] : @{};
            if (page) { entry[@"k"] = page; [usedPages addObject:page]; }
            entry[@"t"] = typeFor(page ? boxNames[page] : @"", box, base);
            NSString *period = box[@"p"]; if (period.length) entry[@"p"] = plainValue(period);
            NSString *speed = box[@"s"] ?: box[@"speed"]; if (speed.length) entry[@"v"] = plainValue(speed);
            NSString *discoverer = box[@"discoverer"]; if (discoverer.length) entry[@"d"] = plainValue(discoverer);
            NSString *year = box[@"discoveryear"]; if (year.length) entry[@"y"] = plainValue(year);
            [entries addObject:entry];
            texts[name] = text;
        }
        [entries sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
            return [a[@"n"] localizedStandardCompare:b[@"n"]];
        }];

        // Packs of about 1 MB raw, in index order; each entry records its pack.
        NSMutableArray<NSData *> *packs = [NSMutableArray array];
        NSMutableDictionary *pack = [NSMutableDictionary dictionary];
        NSUInteger packBytes = 0;
        NSMutableArray *finalEntries = [NSMutableArray array];
        for (NSDictionary *e in entries) {
            NSString *text = texts[e[@"f"]];
            if (packBytes && packBytes + text.length > (1u << 20)) { [packs addObject:gzip(json(pack))]; pack = [NSMutableDictionary dictionary]; packBytes = 0; }
            pack[e[@"f"]] = text; packBytes += text.length;
            NSMutableDictionary *m = [e mutableCopy];
            m[@"pk"] = @(packs.count);
            [finalEntries addObject:m];
        }
        if (pack.count) [packs addObject:gzip(json(pack))];

        // Lexicon: every page some pattern links to, plus the pages those
        // pages link to, so that links inside the lexicon mostly resolve.
        NSMutableDictionary<NSString *, NSString *> *lexicon = [NSMutableDictionary dictionary];
        NSRegularExpression *marker = rx(@"\\[\\[([^|\\]]+)\\|([^\\]]*)\\]\\]");
        NSMutableArray<NSString *> *queue = [[usedPages allObjects] mutableCopy];
        NSMutableSet *seen = [NSMutableSet setWithArray:queue];
        for (NSUInteger qi = 0; qi < queue.count; ++qi) {
            NSString *title = queue[qi];
            NSString *text = lexiconText(pages[title]);
            if (!text.length) continue;
            // Resolve link targets through redirects; unknown targets become plain text.
            BOOL linkedPage = qi < usedPages.count;
            text = subBlock(text, marker, ^NSString *(NSTextCheckingResult *m, NSString *t) {
                NSString *target = resolve(group(m, t, 1));
                NSString *label = group(m, t, 2);
                if (!target) return label;
                if (linkedPage && ![seen containsObject:target]) { [seen addObject:target]; [queue addObject:target]; }
                return [NSString stringWithFormat:@"\uE000%@|%@\uE001", target, label];
            });
            lexicon[title] = text;
        }
        // Links to pages that did not make it into the lexicon become text.
        NSRegularExpression *pending = rx(@"\uE000([^|\uE001]+)\\|([^\uE001]*)\uE001");
        for (NSString *title in lexicon.allKeys) {
            lexicon[title] = subBlock(lexicon[title], pending, ^NSString *(NSTextCheckingResult *m, NSString *t) {
                NSString *target = group(m, t, 1), *label = group(m, t, 2);
                return lexicon[target] ? [NSString stringWithFormat:@"[[%@|%@]]", target, label] : label;
            });
        }

        NSData *indexData = gzip(json(@{@"entries": finalEntries}));
        NSData *lexiconData = gzip(json(lexicon));
        NSMutableArray *fileList = [NSMutableArray array];
        __block CC_SHA256_CTX sha; CC_SHA256_Init(&sha);
        void (^write)(NSString *, NSData *) = ^(NSString *n, NSData *d) {
            NSError *e = nil;
            if (![d writeToFile:[outDir stringByAppendingPathComponent:n] options:0 error:&e]) fail(e.description);
            [fileList addObject:@{@"path": n, @"size": @(d.length)}];
            CC_SHA256_Update(&sha, n.UTF8String, (CC_LONG)strlen(n.UTF8String));
            CC_SHA256_Update(&sha, d.bytes, (CC_LONG)d.length);
        };
        write(@"index.bin", indexData);
        write(@"lexicon.bin", lexiconData);
        for (NSUInteger i = 0; i < packs.count; ++i) write([NSString stringWithFormat:@"pack-%lu.bin", (unsigned long)i], packs[i]);
        unsigned char digest[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256_Final(digest, &sha);
        NSMutableString *catalogId = [NSMutableString string];
        for (int i = 0; i < 8; ++i) [catalogId appendFormat:@"%02x", digest[i]];
        NSUInteger total = 0;
        for (NSDictionary *f in fileList) total += [f[@"size"] unsignedIntegerValue];
        NSDictionary *manifest = @{@"id": catalogId, @"files": fileList, @"patterns": @(finalEntries.count),
            @"lexicon": @(lexicon.count), @"bytes": @(total)};
        if (![[NSJSONSerialization dataWithJSONObject:manifest options:NSJSONWritingSortedKeys error:nil]
                writeToFile:[outDir stringByAppendingPathComponent:@"catalog.json"] atomically:NO]) fail(@"manifest");

        NSMutableString *report = [NSMutableString string];
        [report appendFormat:@"Catalog %@: %lu patterns, %lu lexicon pages, %lu packs, %.1f MB compressed.\n",
            catalogId, (unsigned long)finalEntries.count, (unsigned long)lexicon.count, (unsigned long)packs.count, total / 1048576.0];
        [report appendFormat:@"Dropped %lu files (not accepted by the core):\n", (unsigned long)dropped.count];
        for (NSString *d in dropped) [report appendFormat:@"  %@\n", d];
        [report writeToFile:reportPath atomically:NO encoding:NSUTF8StringEncoding error:nil];
        printf("Catalog %s: %lu patterns, %lu lexicon pages, %.1f MB compressed, %lu dropped (see %s).\n",
            catalogId.UTF8String, (unsigned long)finalEntries.count, (unsigned long)lexicon.count, total / 1048576.0,
            (unsigned long)dropped.count, reportPath.UTF8String);
    }
    return 0;
}
