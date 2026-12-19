/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: libxml2 (XML DOM parsing, recursive tree traversal,
 * attribute lookup, and XPath evaluation on a synthetic ~400 KiB catalog document).
 */

#include "../lib/bench_common.h"
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xpath.h>
#include <string.h>

typedef struct {
    char  *xml;
    size_t xml_len;
} XmlCtx;

static void build_xml_doc(XmlCtx *ctx) {
    size_t cap = 600u * 1024u;
    char *buf = (char *)malloc(cap);
    if (!buf) exit(1);
    size_t pos = 0;
    pos += (size_t)snprintf(buf + pos, cap - pos,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<catalog version=\"2.4\">\n");
    static const char *const cats[4] = { "compiler", "runtime", "embedded", "numeric" };
    for (int i = 0; i < 1600; ++i) {
        pos += (size_t)snprintf(buf + pos, cap - pos,
            "  <package id=\"pkg-%04d\" category=\"%s\" active=\"%s\">\n"
            "    <name>module_%d_core</name>\n"
            "    <metrics cycles=\"%d\" bytes=\"%d\">%.4f</metrics>\n"
            "    <deps><dep ref=\"pkg-%04d\"/><dep ref=\"pkg-%04d\"/></deps>\n"
            "  </package>\n",
            i, cats[i & 3], (i % 3 == 0) ? "true" : "false",
            i, 1000 + (i * 37) % 9000, 256 + (i * 53) % 4096,
            (double)((i * 19) % 1000) / 10.0,
            (i + 7) % 1600, (i + 31) % 1600);
    }
    pos += (size_t)snprintf(buf + pos, cap - pos, "</catalog>\n");
    ctx->xml = buf;
    ctx->xml_len = pos;
}

static uint64_t walk_dom(xmlNode *node, uint64_t h) {
    for (xmlNode *cur = node; cur; cur = cur->next) {
        h = (h * UINT64_C(1099511628211)) ^ (uint64_t)cur->type;
        if (cur->type == XML_ELEMENT_NODE && cur->name) {
            h = bench_fnv1a(cur->name, strlen((const char *)cur->name), h);
            for (xmlAttr *a = cur->properties; a; a = a->next) {
                if (a->name) h = bench_fnv1a(a->name, strlen((const char *)a->name), h);
                xmlChar *val = xmlGetProp(cur, a->name);
                if (val) {
                    h = bench_fnv1a(val, strlen((const char *)val), h);
                    xmlFree(val);
                }
            }
        } else if (cur->type == XML_TEXT_NODE && cur->content) {
            h = bench_fnv1a(cur->content, strlen((const char *)cur->content), h);
        }
        if (cur->children) h = walk_dom(cur->children, h);
    }
    return h;
}

static uint64_t bench_libxml2_iter(void *vp) {
    XmlCtx *ctx = (XmlCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);
    for (int rep = 0; rep < 3; ++rep) {
        xmlDocPtr doc = xmlReadMemory(ctx->xml, (int)ctx->xml_len, "catalog.xml", NULL,
                                      XML_PARSE_NONET | XML_PARSE_COMPACT);
        if (!doc) {
            fprintf(stderr, "libxml2 xmlReadMemory failed\n");
            exit(1);
        }
        chk = walk_dom(xmlDocGetRootElement(doc), chk);

        xmlXPathContextPtr xctx = xmlXPathNewContext(doc);
        if (xctx) {
            xmlXPathObjectPtr obj = xmlXPathEvalExpression(
                (const xmlChar *)"//package[@active='true' and @category='embedded']/metrics", xctx);
            if (obj && obj->nodesetval) {
                chk ^= (uint64_t)(uint32_t)obj->nodesetval->nodeNr * UINT64_C(0x9e3779b97f4a7c15);
            }
            if (obj) xmlXPathFreeObject(obj);
            xmlXPathFreeContext(xctx);
        }
        xmlFreeDoc(doc);
    }
    return chk;
}

int main(void) {
    xmlInitParser();
    XmlCtx ctx;
    build_xml_doc(&ctx);
    int rc = bench_run_harness("libxml2", bench_libxml2_iter, &ctx, 1, 7);
    free(ctx.xml);
    xmlCleanupParser();
    return rc;
}
