/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2017 inspired: 523/623.xalancbmk (XML to HTML via XSLT).
 * Recursive-descent XML DOM builder into a node arena followed by XPath/XSLT
 * recursive tree transformation and HTML emission into an output buffer
 * (tree building, tag/attribute scanning, deep tree walks; pure C99).
 */
#include <string.h>
#include "bench_c_harness.h"

#define MAX_XML_NODES 16384
#define MAX_XML_ATTRS 32768
#define OUT_BUF_CAP   (512u * 1024u)

typedef struct {
    const char *key;
    uint16_t klen;
    const char *val;
    uint16_t vlen;
} XmlAttr;

typedef struct {
    uint8_t is_text;
    const char *name;
    uint16_t nlen;
    int32_t first_attr;
    int16_t nattrs;
    int32_t first_child;
    int32_t last_child;
    int32_t next_sib;
} XmlNode;

typedef struct {
    XmlNode nodes[MAX_XML_NODES];
    XmlAttr attrs[MAX_XML_ATTRS];
    int32_t nnodes;
    int32_t nattrs;
    const char *p;
    const char *end;
} XmlParser;

static int32_t alloc_node(XmlParser *xp, uint8_t is_text, const char *name, uint16_t nlen) {
    if (xp->nnodes >= MAX_XML_NODES) return -1;
    int32_t id = xp->nnodes++;
    XmlNode *n = &xp->nodes[id];
    n->is_text = is_text;
    n->name = name;
    n->nlen = nlen;
    n->first_attr = xp->nattrs;
    n->nattrs = 0;
    n->first_child = -1;
    n->last_child = -1;
    n->next_sib = -1;
    return id;
}

static void add_child(XmlParser *xp, int32_t parent, int32_t child) {
    if (parent < 0 || child < 0) return;
    XmlNode *pn = &xp->nodes[parent];
    if (pn->first_child < 0) {
        pn->first_child = child;
        pn->last_child = child;
    } else {
        xp->nodes[pn->last_child].next_sib = child;
        pn->last_child = child;
    }
}

static void skip_ws(XmlParser *xp) {
    while (xp->p < xp->end) {
        char c = *xp->p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') xp->p++;
        else break;
    }
}

static int is_name_ch(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == ':';
}

static int32_t parse_element(XmlParser *xp, int depth) {
    if (depth > 32) return -1;
    skip_ws(xp);
    if (xp->p >= xp->end || *xp->p != '<') return -1;
    xp->p++; /* skip '<' */
    if (xp->p >= xp->end || *xp->p == '/') return -1;

    const char *tstart = xp->p;
    while (xp->p < xp->end && is_name_ch(*xp->p)) xp->p++;
    uint16_t tlen = (uint16_t)(xp->p - tstart);
    int32_t nid = alloc_node(xp, 0, tstart, tlen);
    if (nid < 0) return -1;

    /* Parse attributes */
    for (;;) {
        skip_ws(xp);
        if (xp->p >= xp->end) return nid;
        if (*xp->p == '>' || (*xp->p == '/' && xp->p + 1 < xp->end && xp->p[1] == '>')) {
            break;
        }
        const char *ks = xp->p;
        while (xp->p < xp->end && is_name_ch(*xp->p)) xp->p++;
        uint16_t kl = (uint16_t)(xp->p - ks);
        skip_ws(xp);
        if (xp->p < xp->end && *xp->p == '=') xp->p++;
        skip_ws(xp);
        const char *vs = xp->p;
        uint16_t vl = 0;
        if (xp->p < xp->end && (*xp->p == '"' || *xp->p == '\'')) {
            char q = *xp->p++;
            vs = xp->p;
            while (xp->p < xp->end && *xp->p != q) xp->p++;
            vl = (uint16_t)(xp->p - vs);
            if (xp->p < xp->end) xp->p++;
        }
        if (xp->nattrs < MAX_XML_ATTRS) {
            XmlAttr *a = &xp->attrs[xp->nattrs++];
            a->key = ks;
            a->klen = kl;
            a->val = vs;
            a->vlen = vl;
            xp->nodes[nid].nattrs++;
        }
    }

    if (xp->p + 1 < xp->end && xp->p[0] == '/' && xp->p[1] == '>') {
        xp->p += 2;
        return nid;
    }
    if (xp->p < xp->end && *xp->p == '>') xp->p++;

    /* Parse children until matching </tag> */
    while (xp->p < xp->end) {
        if (*xp->p == '<') {
            if (xp->p + 1 < xp->end && xp->p[1] == '/') {
                xp->p += 2;
                while (xp->p < xp->end && *xp->p != '>') xp->p++;
                if (xp->p < xp->end) xp->p++;
                break;
            }
            int32_t ch = parse_element(xp, depth + 1);
            if (ch < 0) break;
            add_child(xp, nid, ch);
        } else {
            const char *ts = xp->p;
            while (xp->p < xp->end && *xp->p != '<') xp->p++;
            uint16_t tl = (uint16_t)(xp->p - ts);
            /* Trim pure whitespace text nodes */
            int nonws = 0;
            for (uint16_t k = 0; k < tl; ++k) {
                char c = ts[k];
                if (c != ' ' && c != '\t' && c != '\n' && c != '\r') { nonws = 1; break; }
            }
            if (nonws) {
                int32_t tn = alloc_node(xp, 1, ts, tl);
                add_child(xp, nid, tn);
            }
        }
    }
    return nid;
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} OutBuf;

static inline void out_str(OutBuf *ob, const char *s, size_t n) {
    if (ob->len + n <= ob->cap) {
        memcpy(ob->buf + ob->len, s, n);
        ob->len += n;
    }
}

static inline void out_lit(OutBuf *ob, const char *s) {
    out_str(ob, s, strlen(s));
}

static void out_escaped(OutBuf *ob, const char *s, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        char c = s[i];
        if (c == '&') out_lit(ob, "&amp;");
        else if (c == '<') out_lit(ob, "&lt;");
        else if (c == '>') out_lit(ob, "&gt;");
        else if (ob->len < ob->cap) ob->buf[ob->len++] = c;
    }
}

static int tag_eq(const XmlNode *n, const char *lit) {
    size_t l = strlen(lit);
    return n->nlen == l && memcmp(n->name, lit, l) == 0;
}

static const XmlAttr *find_attr(const XmlParser *xp, const XmlNode *n, const char *key) {
    size_t kl = strlen(key);
    for (int i = 0; i < n->nattrs; ++i) {
        const XmlAttr *a = &xp->attrs[n->first_attr + i];
        if (a->klen == kl && memcmp(a->key, key, kl) == 0) return a;
    }
    return NULL;
}

/* XSLT-like recursive template transform: catalog/book/chapter/item -> HTML */
static uint64_t xslt_transform(const XmlParser *xp, int32_t nid, OutBuf *ob) {
    const XmlNode *n = &xp->nodes[nid];
    if (n->is_text) {
        out_escaped(ob, n->name, n->nlen);
        return (uint64_t)n->nlen;
    }

    uint64_t score = 1;
    const char *html_tag = "div";
    if (tag_eq(n, "catalog")) html_tag = "section";
    else if (tag_eq(n, "book")) html_tag = "article";
    else if (tag_eq(n, "title")) html_tag = "h2";
    else if (tag_eq(n, "author")) html_tag = "span";
    else if (tag_eq(n, "chapter")) html_tag = "ul";
    else if (tag_eq(n, "item")) html_tag = "li";
    else if (tag_eq(n, "price")) html_tag = "strong";

    out_lit(ob, "<");
    out_lit(ob, html_tag);
    const XmlAttr *id = find_attr(xp, n, "id");
    if (id) {
        out_lit(ob, " data-id=\"");
        out_escaped(ob, id->val, id->vlen);
        out_lit(ob, "\"");
        score += 3;
    }
    const XmlAttr *cat = find_attr(xp, n, "category");
    if (cat) {
        out_lit(ob, " class=\"");
        out_escaped(ob, cat->val, cat->vlen);
        out_lit(ob, "\"");
        score += 5;
    }
    out_lit(ob, ">");

    for (int32_t c = n->first_child; c >= 0; c = xp->nodes[c].next_sib) {
        score = score * 33u + xslt_transform(xp, c, ob);
    }

    out_lit(ob, "</");
    out_lit(ob, html_tag);
    out_lit(ob, ">");
    return score;
}

static uint64_t bench_kernel(void) {
    static char *xml_doc = NULL;
    static size_t xml_len = 0;
    static XmlParser *xp = NULL;
    static char *out_buf = NULL;

    if (!xml_doc) {
        const char *entry =
            "<book id=\"b101\" category=\"systems\" lang=\"en\">"
            "<title>Compilers &amp; Runtime Architecture</title>"
            "<author id=\"a7\">Jane Doe</author>"
            "<price currency=\"USD\">49.95</price>"
            "<chapter id=\"c1\"><item>SSA Construction</item><item>GVN &amp; LICM</item><item>RegAlloc</item></chapter>"
            "<chapter id=\"c2\"><item>ARM64 ISel</item><item>Vectorization</item></chapter>"
            "</book>\n";
        const size_t elen = strlen(entry);
        const size_t nbooks = 600;
        xml_len = 9 + elen * nbooks + 10;
        xml_doc = (char *)malloc(xml_len + 1);
        memcpy(xml_doc, "<catalog>", 9);
        for (size_t i = 0; i < nbooks; ++i) {
            memcpy(xml_doc + 9 + i * elen, entry, elen);
            xml_doc[9 + i * elen + 11] = (char)('0' + (i % 10u));
            xml_doc[9 + i * elen + 12] = (char)('0' + ((i / 10u) % 10u));
        }
        memcpy(xml_doc + 9 + nbooks * elen, "</catalog>", 10);
        xml_doc[xml_len] = '\0';
        xp = (XmlParser *)malloc(sizeof(XmlParser));
        out_buf = (char *)malloc(OUT_BUF_CAP);
    }

    uint64_t acc = 0;
    for (int pass = 0; pass < 4; ++pass) {
        xp->nnodes = 0;
        xp->nattrs = 0;
        xp->p = xml_doc;
        xp->end = xml_doc + xml_len;

        int32_t root = parse_element(xp, 0);
        OutBuf ob;
        ob.buf = out_buf;
        ob.len = 0;
        ob.cap = OUT_BUF_CAP;

        uint64_t score = (root >= 0) ? xslt_transform(xp, root, &ob) : 0;
        uint64_t h = UINT64_C(14695981039346656037);
        for (size_t i = 0; i < ob.len; ++i) {
            h ^= (unsigned char)ob.buf[i];
            h *= UINT64_C(1099511628211);
        }
        acc ^= score ^ h ^ (uint64_t)ob.len;
    }
    return acc;
}
