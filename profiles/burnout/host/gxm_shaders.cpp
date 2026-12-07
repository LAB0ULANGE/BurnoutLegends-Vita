// Own GXM renderer, G2 (2026-11-23): GLSL -> Cg, see gxm_shaders.hpp.
#include "gxm_shaders.hpp"

#include <cctype>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace burnout::gxm {
namespace {

// ---------------------------------------------------------------- preprocessor
struct Eval {
    const std::map<std::string, std::string> &macros;
    const std::string &text;
    std::size_t at{};

    void space() {
        while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at]))) ++at;
    }
    bool eat(const char *op) {
        space();
        const std::size_t n = std::char_traits<char>::length(op);
        if (text.compare(at, n, op) != 0) return false;
        // "<" must not eat "<=", "=" never alone, "!" not "!=", "&" not "&&".
        if (n == 1 && at + 1 < text.size() && (text[at + 1] == '=' || (op[0] == '&' && text[at + 1] == '&') || (op[0] == '|' && text[at + 1] == '|')))
            return false;
        at += n;
        return true;
    }
    double value_of(const std::string &name, int depth) {
        const auto it = macros.find(name);
        if (it == macros.end() || depth > 8) return 0.0;
        Eval inner{macros, it->second};
        return inner.expression(depth + 1);
    }
    double primary(int depth) {
        space();
        if (eat("(")) {
            const double v = expression(depth);
            eat(")");
            return v;
        }
        if (eat("!")) return primary(depth) == 0.0 ? 1.0 : 0.0;
        if (eat("-")) return -primary(depth);
        if (at < text.size() && (std::isdigit(static_cast<unsigned char>(text[at])) || text[at] == '.')) {
            char *end = nullptr;
            const double v = std::strtod(text.c_str() + at, &end);
            at = static_cast<std::size_t>(end - text.c_str());
            while (at < text.size() && (text[at] == 'u' || text[at] == 'U' || text[at] == 'f')) ++at;
            return v;
        }
        std::string name;
        while (at < text.size() && (std::isalnum(static_cast<unsigned char>(text[at])) || text[at] == '_')) name += text[at++];
        if (name == "defined") {
            space();
            const bool paren = eat("(");
            space();
            std::string id;
            while (at < text.size() && (std::isalnum(static_cast<unsigned char>(text[at])) || text[at] == '_')) id += text[at++];
            if (paren) eat(")");
            return macros.count(id) != 0u ? 1.0 : 0.0;
        }
        return value_of(name, depth);
    }
    double product(int depth) {
        double v = primary(depth);
        for (;;) {
            if (eat("*")) v *= primary(depth);
            else if (eat("/")) { const double d = primary(depth); v = d != 0.0 ? v / d : 0.0; }
            else return v;
        }
    }
    double sum(int depth) {
        double v = product(depth);
        for (;;) {
            if (eat("+")) v += product(depth);
            else if (eat("-")) v -= product(depth);
            else return v;
        }
    }
    double compare(int depth) {
        double v = sum(depth);
        for (;;) {
            if (eat("<=")) v = v <= sum(depth) ? 1.0 : 0.0;
            else if (eat(">=")) v = v >= sum(depth) ? 1.0 : 0.0;
            else if (eat("<")) v = v < sum(depth) ? 1.0 : 0.0;
            else if (eat(">")) v = v > sum(depth) ? 1.0 : 0.0;
            else return v;
        }
    }
    double equality(int depth) {
        double v = compare(depth);
        for (;;) {
            if (eat("==")) v = v == compare(depth) ? 1.0 : 0.0;
            else if (eat("!=")) v = v != compare(depth) ? 1.0 : 0.0;
            else return v;
        }
    }
    double conjunction(int depth) {
        double v = equality(depth);
        while (eat("&&")) {
            const double r = equality(depth);
            v = v != 0.0 && r != 0.0 ? 1.0 : 0.0;
        }
        return v;
    }
    double expression(int depth = 0) {
        double v = conjunction(depth);
        while (eat("||")) {
            const double r = conjunction(depth);
            v = v != 0.0 || r != 0.0 ? 1.0 : 0.0;
        }
        return v;
    }
};

std::string trim(const std::string &s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// The lines that survive the conditionals (#define lines kept for Cg).
std::vector<std::string> preprocess(const std::string &source) {
    std::map<std::string, std::string> macros;
    struct Frame {
        bool parent, taken, active;
    };
    std::vector<Frame> stack;
    const auto active = [&] { return stack.empty() || stack.back().active; };
    std::vector<std::string> out;
    std::istringstream in(source);
    std::string line;
    while (std::getline(in, line)) {
        const std::string t = trim(line);
        if (t.empty() || t[0] != '#') {
            if (active()) out.push_back(line);
            continue;
        }
        std::string directive, rest;
        {
            std::size_t i = 1;
            while (i < t.size() && std::isspace(static_cast<unsigned char>(t[i]))) ++i;
            while (i < t.size() && std::isalpha(static_cast<unsigned char>(t[i]))) directive += t[i++];
            rest = trim(t.substr(i));
            // A trailing // comment is not part of an expression.
            if (const std::size_t c = rest.find("//"); c != std::string::npos) rest = trim(rest.substr(0, c));
        }
        const auto eval = [&](const std::string &e) {
            Eval ev{macros, e};
            return ev.expression() != 0.0;
        };
        if (directive == "if" || directive == "ifdef" || directive == "ifndef") {
            const bool parent = active();
            bool cond = false;
            if (directive == "if") cond = parent && eval(rest);
            else if (directive == "ifdef") cond = macros.count(rest) != 0u;
            else cond = macros.count(rest) == 0u;
            cond = cond && parent;
            stack.push_back({parent, cond, cond});
        } else if (directive == "elif") {
            if (stack.empty()) continue;
            Frame &f = stack.back();
            const bool cond = f.parent && !f.taken && eval(rest);
            f.active = cond;
            f.taken = f.taken || cond;
        } else if (directive == "else") {
            if (stack.empty()) continue;
            Frame &f = stack.back();
            f.active = f.parent && !f.taken;
            f.taken = true;
        } else if (directive == "endif") {
            if (!stack.empty()) stack.pop_back();
        } else if (directive == "define") {
            if (!active()) continue;
            std::size_t i = 0;
            std::string name;
            while (i < rest.size() && (std::isalnum(static_cast<unsigned char>(rest[i])) || rest[i] == '_')) name += rest[i++];
            macros[name] = trim(rest.substr(i));
            out.push_back(line);
        }
        // #version, #extension and anything else: dropped.
    }
    return out;
}

// ---------------------------------------------------------------- translation
// The helpers first, then the macros (atan inside glsl_atan stays Cg's).
const char *kHeader = R"(float glsl_mod(float x, float y) { return x - y * floor(x / y); }
float2 glsl_mod(float2 x, float y) { return x - y * floor(x / y); }
float3 glsl_mod(float3 x, float y) { return x - y * floor(x / y); }
float4 glsl_mod(float4 x, float y) { return x - y * floor(x / y); }
float2 glsl_mod(float2 x, float2 y) { return x - y * floor(x / y); }
float3 glsl_mod(float3 x, float3 y) { return x - y * floor(x / y); }
float4 glsl_mod(float4 x, float4 y) { return x - y * floor(x / y); }
bool2 glsl_equal(float2 a, float2 b) { return a == b; }
bool3 glsl_equal(float3 a, float3 b) { return a == b; }
bool4 glsl_equal(float4 a, float4 b) { return a == b; }
bool2 glsl_not_equal(float2 a, float2 b) { return a != b; }
bool3 glsl_not_equal(float3 a, float3 b) { return a != b; }
bool4 glsl_not_equal(float4 a, float4 b) { return a != b; }
float glsl_atan(float y_over_x) { return atan(y_over_x); }
float glsl_atan(float y, float x) { return atan2(y, x); }
#define vec2 float2
#define vec3 float3
#define vec4 float4
#define hvec4 half4
#define hvec3 half3
#define hfloat half
#define ivec2 int2
#define ivec3 int3
#define ivec4 int4
#define bvec2 bool2
#define bvec3 bool3
#define bvec4 bool4
#define mat2 float2x2
#define mat3 float3x3
#define mat4 float4x4
#define texture2D tex2D
#define mix lerp
#define fract frac
#define inversesqrt rsqrt
#define dFdx ddx
#define dFdy ddy
#define mod glsl_mod
#define equal glsl_equal
#define notEqual glsl_not_equal
#define atan glsl_atan
)";

bool ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// `NAME * operand` -> `mul(operand, NAME)` for the matrix uniforms; the
// operand is an identifier (with members/indices) or a call with its
// parentheses.
std::string rewrite_products(std::string line, const std::vector<std::string> &matrices) {
    for (const std::string &m : matrices) {
        std::size_t from = 0;
        for (;;) {
            const std::size_t at = line.find(m, from);
            if (at == std::string::npos) break;
            const std::size_t end = at + m.size();
            if ((at > 0 && ident_char(line[at - 1])) || (end < line.size() && ident_char(line[end]))) {
                from = end;
                continue;
            }
            std::size_t i = end;
            while (i < line.size() && line[i] == ' ') ++i;
            if (i >= line.size() || line[i] != '*') {
                from = end;
                continue;
            }
            ++i;
            while (i < line.size() && line[i] == ' ') ++i;
            const std::size_t op_start = i;
            while (i < line.size() && (ident_char(line[i]) || line[i] == '.')) ++i;
            if (i < line.size() && (line[i] == '(' || line[i] == '[')) {
                int depth = 0;
                do {
                    if (line[i] == '(' || line[i] == '[') ++depth;
                    else if (line[i] == ')' || line[i] == ']') --depth;
                    ++i;
                } while (i < line.size() && depth > 0);
                while (i < line.size() && (ident_char(line[i]) || line[i] == '.')) ++i;
            }
            const std::string operand = line.substr(op_start, i - op_start);
            const std::string replaced = "mul(" + operand + ", " + m + ")";
            line = line.substr(0, at) + replaced + line.substr(i);
            from = at + replaced.size();
        }
    }
    return line;
}

int varying_slot(const std::string &name, std::map<std::string, int> &others) {
    if (name == "v_texcoord") return 0;
    if (name == "v_color") return 1;
    if (name == "v_fog") return 2;
    auto it = others.find(name);
    if (it != others.end()) return it->second;
    const int slot = 3 + static_cast<int>(others.size());
    others[name] = slot;
    return slot;
}

}  // namespace

std::string glsl_to_cg(const std::string &defines, const std::string &glsl, bool fragment) {
    const std::vector<std::string> lines = preprocess(defines + "\n#define GXM_CG 1\n" + glsl);
    struct Decl {
        std::string type, name;
    };
    std::vector<Decl> attributes, varyings;
    std::vector<std::string> matrices;
    for (const std::string &line : lines) {
        std::istringstream words(trim(line));
        std::string q, type, name;
        words >> q >> type >> name;
        if (q == "uniform" && (type == "mat4" || type == "mat3" || type == "mat2")) {
            if (!name.empty() && name.back() == ';') name.pop_back();
            matrices.push_back(name);
        }
    }
    std::string body;
    int depth = 0;
    for (const std::string &raw : lines) {
        const std::string t = trim(raw);
        if (t.rfind("precision ", 0) == 0) continue;
        std::string line = raw;
        if (depth == 0 && (t.rfind("attribute ", 0) == 0 || t.rfind("varying ", 0) == 0)) {
            std::istringstream words(t);
            std::string q, type, name;
            words >> q >> type >> name;
            while (!name.empty() && (name.back() == ';' || name.back() == ' ')) name.pop_back();
            (q == "attribute" ? attributes : varyings).push_back({type, name});
            line = "static " + type + " " + name + ";";
        } else if (depth == 0 && t.rfind("const ", 0) == 0) {
            line = "static " + raw;  // a global non-uniform (Cg makes globals uniforms)
        } else {
            if (const std::size_t m = line.find("void main()"); m != std::string::npos) line.replace(m, 11, "void glsl_main()");
            line = rewrite_products(line, matrices);
        }
        for (char c : t) {
            if (c == '{') ++depth;
            else if (c == '}') --depth;
        }
        body += line;
        body += '\n';
    }
    std::string out = kHeader;
    out += fragment ? "static float4 gl_FragColor;\n" : "static float4 gl_Position;\n";
    out += body;
    std::map<std::string, int> others;
    if (!fragment) {
        out += "void main(";
        bool first = true;
        const auto sep = [&] {
            if (!first) out += ", ";
            first = false;
        };
        for (const Decl &a : attributes) {
            sep();
            out += a.type + " " + a.name + "_in";
        }
        for (const Decl &v : varyings) {
            sep();
            out += "out " + v.type + " " + v.name + "_out : TEXCOORD" + std::to_string(varying_slot(v.name, others));
        }
        sep();
        out += "out float4 gl_Position_out : POSITION) {\n";
        for (const Decl &a : attributes) out += "    " + a.name + " = " + a.name + "_in;\n";
        out += "    glsl_main();\n";
        for (const Decl &v : varyings) out += "    " + v.name + "_out = " + v.name + ";\n";
        out += "    gl_Position_out = gl_Position;\n}\n";
    } else {
        out += "float4 main(";
        bool first = true;
        for (const Decl &v : varyings) {
            if (!first) out += ", ";
            first = false;
            out += v.type + " " + v.name + "_in : TEXCOORD" + std::to_string(varying_slot(v.name, others));
        }
        out += ") : COLOR {\n";
        for (const Decl &v : varyings) out += "    " + v.name + " = " + v.name + "_in;\n";
        out += "    glsl_main();\n    return gl_FragColor;\n}\n";
    }
    return out;
}

}  // namespace burnout::gxm
