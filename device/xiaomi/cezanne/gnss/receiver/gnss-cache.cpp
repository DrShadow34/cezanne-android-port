// SPDX-License-Identifier: MIT
/*
 * The receiver's cache of decoded ephemerides and ionosphere coefficients
 * (cache/decoded.json), in the Arch service's format: {"eph": {"G5": [{field:
 * number, ..., "toc", "toe_abs", ["iodc"], ["confirmed": bool]}, ...], ...},
 * "iono": ["G" | "C", [alpha x 4], [beta x 4]] | null}. jsoncpp instead of
 * json-glib (Android); numbers may come as integers or booleans (files
 * written by the Python receiver).
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>

#include <json/json.h>

#include "gnss.h"

namespace {

bool number(const Json::Value& o, const char* key, double* out) {
    const Json::Value& v = o[key];
    if (v.isBool()) {
        *out = v.asBool() ? 1 : 0;
        return true;
    }
    if (!v.isNumeric()) return false;
    *out = v.asDouble();
    return true;
}

bool ephFromJson(const Json::Value& o, struct eph* e) {
    bool ok = true;
    memset(e, 0, sizeof(*e));
#define X(f) ok = number(o, #f, &e->f) && ok;
    EPH_FIELDS(X)
#undef X
    ok = number(o, "toc", &e->toc) && ok;
    ok = number(o, "toe_abs", &e->toe_abs) && ok;
    if (o.isMember("iodc")) {
        ok = number(o, "iodc", &e->iodc) && ok;
        e->has_iodc = 1;
    }
    e->confirmed = o.isMember("confirmed") ? (o["confirmed"].asBool() ? 1 : 0) : -1;
    return ok;
}

}  // namespace

extern "C" void gnss_cache_load(const char* path, struct eph_map* decoded, struct iono* iono) {
    std::ifstream in(path);
    if (!in) return;
    Json::Value root;
    Json::CharReaderBuilder builder;
    std::string errors;
    if (!Json::parseFromStream(builder, in, &root, &errors) || !root.isObject()) return;

    const Json::Value& eo = root["eph"];
    if (eo.isObject()) {
        for (const std::string& key : eo.getMemberNames()) {
            const Json::Value& a = eo[key];
            if (key.size() < 2 || !a.isArray()) continue;
            struct eph_list* l = eph_map_add(decoded, key[0], atoi(key.c_str() + 1));
            for (const Json::Value& en : a) {
                struct eph e;
                if (en.isObject() && ephFromJson(en, &e)) eph_list_append(l, &e);
            }
        }
    }
    const Json::Value& io = root["iono"];
    if (io.isArray() && io.size() == 3 && io[0].isString() && !io[0].asString().empty()) {
        const Json::Value &al = io[1], &bl = io[2];
        iono->kind = io[0].asString()[0];
        for (Json::ArrayIndex i = 0; i < 4 && al.isArray() && bl.isArray(); i++) {
            iono->alpha[i] = al[i].asDouble();
            iono->beta[i] = bl[i].asDouble();
        }
    }
}

extern "C" void gnss_cache_save(const char* path, const struct eph_map* decoded,
                                const struct iono* iono) {
    Json::Value root(Json::objectValue), eo(Json::objectValue);
    for (size_t i = 0; i < decoded->n; i++) {
        const struct eph_list* l = &decoded->l[i];
        Json::Value a(Json::arrayValue);
        for (size_t k = 0; k < l->n; k++) {
            const struct eph* e = &l->e[k];
            Json::Value o(Json::objectValue);
#define X(f) o[#f] = e->f;
            EPH_FIELDS(X)
#undef X
            o["toc"] = e->toc;
            o["toe_abs"] = e->toe_abs;
            if (e->has_iodc) o["iodc"] = e->iodc;
            if (e->confirmed >= 0) o["confirmed"] = e->confirmed != 0;
            a.append(o);
        }
        char key[16];
        snprintf(key, sizeof(key), "%c%d", l->sys, l->prn);
        eo[key] = a;
    }
    root["eph"] = eo;
    if (iono->kind) {
        Json::Value io(Json::arrayValue), al(Json::arrayValue), bl(Json::arrayValue);
        io.append(std::string(1, iono->kind));
        for (int j = 0; j < 4; j++) {
            al.append(iono->alpha[j]);
            bl.append(iono->beta[j]);
        }
        io.append(al);
        io.append(bl);
        root["iono"] = io;
    } else {
        root["iono"] = Json::Value(Json::nullValue);
    }

    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    writer["precision"] = 17;  // doubles round-trip exactly, as json-glib's %.17g
    std::string tmp = std::string(path) + ".new";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return;
        std::unique_ptr<Json::StreamWriter> w(writer.newStreamWriter());
        w->write(root, &out);
        out << '\n';
        if (!out.good()) return;
    }
    rename(tmp.c_str(), path);
}
