#!/usr/bin/env python3
"""
Compile renderervk's GLSL to Vulkan SPIR-V at build time.

The sources in this directory are renderergl2's, unmodified. This script
enumerates every program GLSL_InitGPUShaders (tr_glsl.c) requests, for each
shader configuration renderervk supports, builds each stage the way
GLSL_GetShaderHeader does (for #version 450), gives every attribute and
varying an explicit location, compiles each vertex/fragment pair with
glslangValidator, checks that the two stages' interfaces agree, and writes one
C file holding the SPIR-V and the table declared in ../vk_shaders.h.

Python 3 standard library only. Run with --help for the options.
"""

import argparse
import concurrent.futures
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import time

GLSL_DIR = os.path.dirname(os.path.abspath(__file__))
RVK_DIR = os.path.dirname(GLSL_DIR)
TR_LOCAL_H = os.path.join(RVK_DIR, "tr_local.h")
VK_SHADERS_H = os.path.join(RVK_DIR, "vk_shaders.h")

# No -Os: it drops uniform block member names, which runtime reflection needs.
GLSLANG_ARGS = ["-V", "-R", "-l", "--amb", "--target-env", "vulkan1.3",
                "--set-default-uniform-block", "Uniforms", "0", "0"]
UNIFORM_BLOCK_NAME = "Uniforms"
SPIRV_VAL_ENV = "vulkan1.3"


# =============================================================================
# What renderervk requests
# =============================================================================

# Attribute names, as GLSL_InitGPUShader2 binds them, and the ATTR_INDEX_* enum
# each is bound to. The values come from tr_local.h.
ATTRIBUTE_BINDINGS = {
    "attr_Position":       "ATTR_INDEX_POSITION",
    "attr_TexCoord0":      "ATTR_INDEX_TEXCOORD",
    "attr_TexCoord1":      "ATTR_INDEX_LIGHTCOORD",
    "attr_Tangent":        "ATTR_INDEX_TANGENT",
    "attr_Normal":         "ATTR_INDEX_NORMAL",
    "attr_Color":          "ATTR_INDEX_COLOR",
    "attr_PaintColor":     "ATTR_INDEX_PAINTCOLOR",
    "attr_LightDirection": "ATTR_INDEX_LIGHTDIRECTION",
    "attr_BoneIndexes":    "ATTR_INDEX_BONE_INDEXES",
    "attr_BoneWeights":    "ATTR_INDEX_BONE_WEIGHTS",
    "attr_Position2":      "ATTR_INDEX_POSITION2",
    "attr_Normal2":        "ATTR_INDEX_NORMAL2",
    "attr_Tangent2":       "ATTR_INDEX_TANGENT2",
}

# Enum values GLSL_GetShaderHeader bakes into every program, in its order.
HEADER_CONSTANT_GROUPS = [
    ("deformGen_t", ["DGEN_WAVE_SIN", "DGEN_WAVE_SQUARE", "DGEN_WAVE_TRIANGLE", "DGEN_WAVE_SAWTOOTH",
                     "DGEN_WAVE_INVERSE_SAWTOOTH", "DGEN_BULGE", "DGEN_MOVE"]),
    ("tcGen_t",     ["TCGEN_LIGHTMAP", "TCGEN_TEXTURE", "TCGEN_ENVIRONMENT_MAPPED", "TCGEN_FOG", "TCGEN_VECTOR"]),
    ("colorGen_t",  ["CGEN_LIGHTING_DIFFUSE"]),
    ("alphaGen_t",  ["AGEN_LIGHTING_SPECULAR", "AGEN_PORTAL"]),
]

# The family name GLSL_InitGPUShader is given, when its source files are named
# differently (renderergl2 loads the built-in copies, so the case never mattered).
FAMILY_SOURCE = {"depthBlur": "depthblur"}

# glRefConfig values renderervk fixes.
GL_REF_CONFIG = {
    "gpuVertexAnimation":   True,
    "glslMaxAnimatedBones": 128,  # IQM_MAX_JOINTS; there is no GL uniform limit to derive it from
    "swizzleNormalmap":     False,
}

# Every cvar GLSL_InitGPUShaders reads to choose a permutation, per shader
# configuration. The generated C carries this table (vk_shaderConfigCvars) and
# the runtime pins the cvars to it, so the two can't disagree. r_pbr selects
# the configuration. r_glossType, r_cubemapSize and r_deluxeSpecular keep
# renderergl2's defaults; r_sunlightMode 0 does not (sun shadows aren't built).
CONFIGS = {
    "classic": {
        "r_normalMapping": 0, "r_specularMapping": 0, "r_deluxeMapping": 0, "r_cubeMapping": 0,
        "r_parallaxMapping": 0, "r_pbr": 0, "r_glossType": 1, "r_cubemapSize": 128,
        "r_deluxeSpecular": 0.3, "r_sunlightMode": 0, "r_dlightMode": 0,
    },
    "pbr": {
        "r_normalMapping": 1, "r_specularMapping": 1, "r_deluxeMapping": 1, "r_cubeMapping": 1,
        "r_parallaxMapping": 0, "r_pbr": 1, "r_glossType": 1, "r_cubemapSize": 128,
        "r_deluxeSpecular": 0.3, "r_sunlightMode": 0, "r_dlightMode": 0,
    },
}

# Families GLSL_InitGPUShaders builds that no configuration can: their defines
# carry runtime cvar values (r_shadowFilter, r_shadowCascadeZFar, r_shadowMapSize)
# and only sun shadows use them, which both configurations leave out.
SKIPPED_FAMILIES = {"shadowmask"}


def c_float(value):
    """Format a float the way C's %f formats a float cvar value."""
    return "%f" % struct.unpack("<f", struct.pack("<f", value))[0]


class Program:
    def __init__(self, family, extra, attribs):
        self.family = family
        self.extra = extra        # the extradefines string, exactly as built in C
        self.attribs = attribs


def enumerate_programs(E, cv):
    """Mirror GLSL_InitGPUShaders for one configuration. Returns [Program]."""
    ref = GL_REF_CONFIG
    progs = []

    def add(family, extra, attribs):
        if family not in SKIPPED_FAMILIES:
            progs.append(Program(family, extra, attribs))

    bones = "#define USE_BONE_ANIMATION\n#define MAX_GLSL_BONES %d\n" % ref["glslMaxAnimatedBones"]

    # --- generic ---
    extradefines = ""
    for i in range(E["GENERICDEF_COUNT"]):
        if (i & E["GENERICDEF_USE_VERTEX_ANIMATION"]) and (i & E["GENERICDEF_USE_BONE_ANIMATION"]):
            continue
        if (i & E["GENERICDEF_USE_BONE_ANIMATION"]) and not ref["glslMaxAnimatedBones"]:
            continue

        attribs = E["ATTR_POSITION"] | E["ATTR_TEXCOORD"] | E["ATTR_LIGHTCOORD"] | E["ATTR_NORMAL"] | E["ATTR_COLOR"]
        extradefines = ""

        if i & E["GENERICDEF_USE_DEFORM_VERTEXES"]:
            extradefines += "#define USE_DEFORM_VERTEXES\n"
        if i & E["GENERICDEF_USE_TCGEN_AND_TCMOD"]:
            extradefines += "#define USE_TCGEN\n"
            extradefines += "#define USE_TCMOD\n"
        if i & E["GENERICDEF_USE_VERTEX_ANIMATION"]:
            if not ref["gpuVertexAnimation"]:
                continue
            extradefines += "#define USE_VERTEX_ANIMATION\n"
            attribs |= E["ATTR_POSITION2"] | E["ATTR_NORMAL2"]
        elif i & E["GENERICDEF_USE_BONE_ANIMATION"]:
            extradefines += bones
            attribs |= E["ATTR_BONE_INDEXES"] | E["ATTR_BONE_WEIGHTS"]
        if i & E["GENERICDEF_USE_FOG"]:
            extradefines += "#define USE_FOG\n"
        if i & E["GENERICDEF_USE_RGBAGEN"]:
            extradefines += "#define USE_RGBAGEN\n"

        add("generic", extradefines, attribs)

    # --- texturecolor: C does not clear extradefines here, so it inherits the last generic's ---
    add("texturecolor", extradefines, E["ATTR_POSITION"] | E["ATTR_TEXCOORD"])

    # --- fogpass ---
    for i in range(E["FOGDEF_COUNT"]):
        if (i & E["FOGDEF_USE_VERTEX_ANIMATION"]) and (i & E["FOGDEF_USE_BONE_ANIMATION"]):
            continue
        if (i & E["FOGDEF_USE_VERTEX_ANIMATION"]) and not ref["gpuVertexAnimation"]:
            continue
        if (i & E["FOGDEF_USE_BONE_ANIMATION"]) and not ref["glslMaxAnimatedBones"]:
            continue

        attribs = E["ATTR_POSITION"] | E["ATTR_NORMAL"] | E["ATTR_TEXCOORD"]
        extradefines = ""

        if i & E["FOGDEF_USE_DEFORM_VERTEXES"]:
            extradefines += "#define USE_DEFORM_VERTEXES\n"
        if i & E["FOGDEF_USE_VERTEX_ANIMATION"]:
            extradefines += "#define USE_VERTEX_ANIMATION\n"
            attribs |= E["ATTR_POSITION2"] | E["ATTR_NORMAL2"]
        elif i & E["FOGDEF_USE_BONE_ANIMATION"]:
            extradefines += bones
            attribs |= E["ATTR_BONE_INDEXES"] | E["ATTR_BONE_WEIGHTS"]

        add("fogpass", extradefines, attribs)

    # --- dlight ---
    for i in range(E["DLIGHTDEF_COUNT"]):
        attribs = E["ATTR_POSITION"] | E["ATTR_NORMAL"] | E["ATTR_TEXCOORD"]
        extradefines = ""
        if i & E["DLIGHTDEF_USE_DEFORM_VERTEXES"]:
            extradefines += "#define USE_DEFORM_VERTEXES\n"
        add("dlight", extradefines, attribs)

    # --- lightall ---
    for i in range(E["LIGHTDEF_COUNT"]):
        lightType = i & E["LIGHTDEF_LIGHTTYPE_MASK"]
        fastLight = not (cv["r_normalMapping"] or cv["r_specularMapping"])

        if (i & E["LIGHTDEF_USE_PARALLAXMAP"]) and not cv["r_parallaxMapping"]:
            continue
        if (i & E["LIGHTDEF_USE_SHADOWMAP"]) and (not lightType or not cv["r_sunlightMode"]):
            continue
        if (i & E["LIGHTDEF_ENTITY_VERTEX_ANIMATION"]) and (i & E["LIGHTDEF_ENTITY_BONE_ANIMATION"]):
            continue
        if (i & E["LIGHTDEF_ENTITY_BONE_ANIMATION"]) and not ref["glslMaxAnimatedBones"]:
            continue

        attribs = E["ATTR_POSITION"] | E["ATTR_TEXCOORD"] | E["ATTR_COLOR"] | E["ATTR_NORMAL"]
        extradefines = ""

        if cv["r_dlightMode"] >= 2:
            extradefines += "#define USE_SHADOWMAP\n"
        if ref["swizzleNormalmap"]:
            extradefines += "#define SWIZZLE_NORMALMAP\n"

        if lightType:
            extradefines += "#define USE_LIGHT\n"
            if fastLight:
                extradefines += "#define USE_FAST_LIGHT\n"

            if lightType == E["LIGHTDEF_USE_LIGHTMAP"]:
                extradefines += "#define USE_LIGHTMAP\n"
                if cv["r_deluxeMapping"] and not fastLight:
                    extradefines += "#define USE_DELUXEMAP\n"
                attribs |= E["ATTR_LIGHTCOORD"] | E["ATTR_LIGHTDIRECTION"]
            elif lightType == E["LIGHTDEF_USE_LIGHT_VECTOR"]:
                extradefines += "#define USE_LIGHT_VECTOR\n"
            elif lightType == E["LIGHTDEF_USE_LIGHT_VERTEX"]:
                extradefines += "#define USE_LIGHT_VERTEX\n"
                attribs |= E["ATTR_LIGHTDIRECTION"]

            if cv["r_normalMapping"]:
                extradefines += "#define USE_NORMALMAP\n"
                attribs |= E["ATTR_TANGENT"]
                if ((i & E["LIGHTDEF_USE_PARALLAXMAP"]) and not (i & E["LIGHTDEF_ENTITY_VERTEX_ANIMATION"])
                        and not (i & E["LIGHTDEF_ENTITY_BONE_ANIMATION"]) and cv["r_parallaxMapping"]):
                    raise SystemExit("build_shaders: parallax mapping is not supported by any configuration")

            if cv["r_specularMapping"]:
                extradefines += "#define USE_SPECULARMAP\n"

            if cv["r_cubeMapping"]:
                extradefines += "#define USE_CUBEMAP\n"
                if cv["r_cubeMapping"] == 2:
                    extradefines += "#define USE_BOX_CUBEMAP_PARALLAX\n"
            elif cv["r_deluxeSpecular"] > 0.000001:
                extradefines += "#define r_deluxeSpecular %s\n" % c_float(cv["r_deluxeSpecular"])

            gloss = {1: "GLOSS_IS_SMOOTHNESS", 2: "GLOSS_IS_ROUGHNESS", 3: "GLOSS_IS_SHININESS"}
            extradefines += "#define %s\n" % gloss.get(cv["r_glossType"], "GLOSS_IS_GLOSS")

        if i & E["LIGHTDEF_USE_SHADOWMAP"]:
            raise SystemExit("build_shaders: sun shadows are not supported by any configuration")

        if i & E["LIGHTDEF_USE_TCGEN_AND_TCMOD"]:
            extradefines += "#define USE_TCGEN\n"
            extradefines += "#define USE_TCMOD\n"

        if i & E["LIGHTDEF_ENTITY_VERTEX_ANIMATION"]:
            extradefines += "#define USE_MODELMATRIX\n"
            if ref["gpuVertexAnimation"]:
                extradefines += "#define USE_VERTEX_ANIMATION\n"
                attribs |= E["ATTR_POSITION2"] | E["ATTR_NORMAL2"]
                if cv["r_normalMapping"]:
                    attribs |= E["ATTR_TANGENT2"]
        elif i & E["LIGHTDEF_ENTITY_BONE_ANIMATION"]:
            extradefines += "#define USE_MODELMATRIX\n"
            extradefines += bones
            attribs |= E["ATTR_BONE_INDEXES"] | E["ATTR_BONE_WEIGHTS"]

        add("lightall", extradefines, attribs)

    # --- shadowfill ---
    for i in range(E["SHADOWMAPDEF_COUNT"]):
        if (i & E["SHADOWMAPDEF_USE_VERTEX_ANIMATION"]) and (i & E["SHADOWMAPDEF_USE_BONE_ANIMATION"]):
            continue
        if (i & E["SHADOWMAPDEF_USE_VERTEX_ANIMATION"]) and not ref["gpuVertexAnimation"]:
            continue
        if (i & E["SHADOWMAPDEF_USE_BONE_ANIMATION"]) and not ref["glslMaxAnimatedBones"]:
            continue

        attribs = E["ATTR_POSITION"] | E["ATTR_NORMAL"] | E["ATTR_TEXCOORD"]
        extradefines = ""
        if i & E["SHADOWMAPDEF_USE_VERTEX_ANIMATION"]:
            extradefines += "#define USE_VERTEX_ANIMATION\n"
            attribs |= E["ATTR_POSITION2"] | E["ATTR_NORMAL2"]
        if i & E["SHADOWMAPDEF_USE_BONE_ANIMATION"]:
            extradefines += bones
            attribs |= E["ATTR_BONE_INDEXES"] | E["ATTR_BONE_WEIGHTS"]

        add("shadowfill", extradefines, attribs)

    # --- single programs ---
    pos_tex = E["ATTR_POSITION"] | E["ATTR_TEXCOORD"]
    add("pshadow", "#define USE_PCF\n#define USE_DISCARD\n", E["ATTR_POSITION"] | E["ATTR_NORMAL"])
    add("down4x", "", pos_tex)
    add("bokeh", "", pos_tex)
    add("tonemap", "", pos_tex)
    add("colorcorrect", "", 0)  # renderervk's final pass: a fullscreen triangle with no vertex input
    for i in range(2):
        add("calclevels4x", "#define FIRST_PASS\n" if not i else "", pos_tex)

    # shadowmask: r_shadowFilter, r_shadowCascadeZFar and r_shadowMapSize defines (SKIPPED_FAMILIES)
    add("shadowmask", None, pos_tex)

    add("ssao", "", pos_tex)
    for i in range(4):
        extradefines = "#define USE_VERTICAL_BLUR\n" if (i & 1) else "#define USE_HORIZONTAL_BLUR\n"
        if not (i & 2):
            extradefines += "#define USE_DEPTH\n"
        add("depthBlur", extradefines, pos_tex)

    return progs


def config_header_defines(cv):
    """The defines GLSL_GetShaderHeader adds from cvars, after the fixed constants."""
    out = ""
    if cv["r_pbr"]:
        out += "#define USE_PBR\n"
    if cv["r_cubeMapping"]:
        size, mips = cv["r_cubemapSize"], 0
        while size:
            size >>= 1
            mips += 1
        out += "#define ROUGHNESS_MIPS float(%d)\n" % max(1, mips - 2)
    return out


def normalize_defines(text):
    """The normalized define set; vk_shaders.h documents this rule for the C side."""
    lines = [line.strip(" \t\r\n") for line in text.split("\n")]
    return "\n".join(sorted(line for line in lines if line))


# =============================================================================
# tr_local.h enums
# =============================================================================

class Unparsed(object):
    def __init__(self, message):
        self.message = message


class EnumValues(dict):
    """Enumerators by name. One that couldn't be evaluated fails only when it is used."""
    def __getitem__(self, name):
        value = dict.__getitem__(self, name)
        if isinstance(value, Unparsed):
            raise SystemExit(value.message)
        return value


def parse_enums(path):
    """Every enumerator in path's enums, as {name: int}."""
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    text = re.sub(r"^\s*#[^\n]*", " ", text, flags=re.M)

    values = EnumValues()
    for body in re.findall(r"\benum\b[^{;]*\{([^}]*)\}", text):
        nxt = 0
        for item in body.split(","):
            item = item.strip()
            if not item:
                continue
            m = re.match(r"^([A-Za-z_]\w*)\s*(?:=\s*(.+))?$", item, re.S)
            if not m:
                raise SystemExit("build_shaders: can't parse enumerator '%s' in %s" % (item, path))
            name, expr = m.group(1), m.group(2)
            if expr is not None:
                try:
                    nxt = eval_c_int(expr, values, path)
                except (SystemExit, ValueError, SyntaxError) as e:  # e.g. an octal literal or an odd expression
                    nxt = Unparsed("build_shaders: can't evaluate enumerator %s = %s in %s (%s)" % (name, expr.strip(), path, e))
            values[name] = nxt
            if isinstance(nxt, Unparsed):
                nxt = Unparsed("build_shaders: enumerator after %s in %s can't be evaluated either" % (name, path))
            else:
                nxt += 1
    return values


def eval_c_int(expr, known, path):
    tokens = re.findall(r"0[xX][0-9a-fA-F]+|\d+|[A-Za-z_]\w*|<<|>>|[|&()~+\-*]|\S", expr)
    out = []
    for t in tokens:
        if re.match(r"^[A-Za-z_]\w*$", t):
            if t not in known:
                raise SystemExit("build_shaders: unknown name '%s' in enum expression '%s' (%s)" % (t, expr.strip(), path))
            out.append(str(known[t]))  # EnumValues raises for an unparsed one
        elif re.match(r"^(0[xX][0-9a-fA-F]+|\d+)$", t):
            out.append(str(int(t, 0)))
        elif t in ("<<", ">>", "|", "&", "(", ")", "~", "+", "-", "*"):
            out.append(t)
        else:
            raise SystemExit("build_shaders: unsupported token '%s' in enum expression '%s' (%s)" % (t, expr.strip(), path))
    return int(eval(" ".join(out), {"__builtins__": {}}, {}))


# =============================================================================
# Stage sources
# =============================================================================

def strip_comments(text):
    """Remove comments, keeping every newline so #line numbers stay right."""
    def keep_newlines(m):
        return "\n" * m.group(0).count("\n")
    return re.sub(r"/\*.*?\*/|//[^\n]*", keep_newlines, text, flags=re.S)


QUALIFIERS = r"(?:(?:flat|smooth|noperspective|centroid|sample|invariant|highp|mediump|lowp)\s+)*"
IO_DECL = re.compile(r"^(\s*)(" + QUALIFIERS + r")(attribute|varying)(\s+" + QUALIFIERS +
                     r")(\w+)\s+(\w+)\s*(?:\[\s*(\d+)\s*\])?\s*;\s*$")
IO_KEYWORD = re.compile(r"\b(attribute|varying)\b")

LOCATION_SIZE = {
    "float": 1, "vec2": 1, "vec3": 1, "vec4": 1,
    "int": 1, "ivec2": 1, "ivec3": 1, "ivec4": 1,
    "uint": 1, "uvec2": 1, "uvec3": 1, "uvec4": 1,
    "mat2": 2, "mat3": 3, "mat4": 4,
    "mat2x2": 2, "mat2x3": 2, "mat2x4": 2,
    "mat3x2": 3, "mat3x3": 3, "mat3x4": 3,
    "mat4x2": 4, "mat4x3": 4, "mat4x4": 4,
}


def io_declarations(text, path):
    """Yield (line index, match) for every attribute/varying declaration in comment-free text."""
    for idx, line in enumerate(text.split("\n")):
        if not IO_KEYWORD.search(line):
            continue
        m = IO_DECL.match(line)
        if not m:
            raise SystemExit("build_shaders: %s:%d: unsupported attribute/varying declaration "
                             "(one declarator per line, no initializer): %s" % (path, idx + 1, line.strip()))
        yield idx, m


def location_count(type_name, array, path):
    if type_name not in LOCATION_SIZE:
        raise SystemExit("build_shaders: %s: varying type '%s' is not supported" % (path, type_name))
    return LOCATION_SIZE[type_name] * (int(array) if array else 1)


def varying_table(stage_files):
    """One location per varying name across a family's stages (all #if branches), sorted by name."""
    sizes = {}
    for path in stage_files:
        text = strip_comments(read_text(path))
        for _, m in io_declarations(text, path):
            if m.group(3) != "varying":
                continue
            name = m.group(6)
            sizes[name] = max(sizes.get(name, 0), location_count(m.group(5), m.group(7), path))
    table, loc = {}, 0
    for name in sorted(sizes):
        table[name] = loc
        loc += sizes[name]
    return table


def add_locations(text, stage, attr_locations, varying_locations, path):
    lines = text.split("\n")
    for idx, m in io_declarations(text, path):
        kind, name = m.group(3), m.group(6)
        if kind == "attribute":
            if stage != "vert":
                raise SystemExit("build_shaders: %s:%d: attribute in a fragment shader" % (path, idx + 1))
            if name not in attr_locations:
                raise SystemExit("build_shaders: %s:%d: attribute '%s' is not bound by GLSL_InitGPUShader2" % (path, idx + 1, name))
            loc = attr_locations[name]
        else:
            loc = varying_locations[name]
        lines[idx] = "%slayout(location = %d) %s" % (m.group(1), loc, lines[idx][len(m.group(1)):])
    return "\n".join(lines)


def stage_header(stage, extra, constants, config_defines, fbuf_uniform):
    """GLSL_GetShaderHeader for #version 450, in its order."""
    h = "#version 450\n"
    h += extra
    if stage == "vert":
        h += "#define attribute in\n"
        h += "#define varying out\n"
    else:
        h += "#define varying in\n"
        h += "layout(location = 0) out vec4 out_Color;\n"
        h += "#define gl_FragColor out_Color\n"
        h += "#define texture2D texture\n"
        h += "#define textureCubeLod textureLod\n"
        h += "#define shadow2D texture\n"
    h += "#ifndef M_PI\n#define M_PI 3.14159265358979323846\n#endif\n"
    for guard, names in HEADER_CONSTANT_GROUPS:
        h += "#ifndef %s\n#define %s\n" % (guard, guard)
        for name in names:
            h += "#define %s %d\n" % (name, constants[name])
        h += "#endif\n"
    if fbuf_uniform:
        # The screen size GL baked in becomes a uniform.
        h += "#ifndef r_FBufScale\n#define r_FBufScale u_FBufScale\nuniform vec2 u_FBufScale;\n#endif\n"
    h += config_defines
    h += "#line 0\n"
    return h


def read_text(path):
    with open(path, "r", encoding="utf-8") as f:
        return f.read()


# =============================================================================
# SPIR-V reflection, enough to check that two stages agree
# =============================================================================

OP_NAME, OP_MEMBER_NAME, OP_ENTRY_POINT = 5, 6, 15
OP_TYPE_BOOL, OP_TYPE_INT, OP_TYPE_FLOAT, OP_TYPE_VECTOR, OP_TYPE_MATRIX = 20, 21, 22, 23, 24
OP_TYPE_IMAGE, OP_TYPE_SAMPLER, OP_TYPE_SAMPLED_IMAGE, OP_TYPE_ARRAY = 25, 26, 27, 28
OP_TYPE_STRUCT, OP_TYPE_POINTER, OP_CONSTANT, OP_VARIABLE = 30, 32, 43, 59
OP_DECORATE, OP_MEMBER_DECORATE = 71, 72
DEC_ARRAY_STRIDE, DEC_MATRIX_STRIDE, DEC_BUILTIN = 6, 7, 11
DEC_LOCATION, DEC_BINDING, DEC_DESCRIPTOR_SET, DEC_OFFSET = 30, 33, 34, 35
SC_UNIFORM_CONSTANT, SC_INPUT, SC_UNIFORM, SC_OUTPUT = 0, 1, 2, 3


def spirv_string(words):
    raw = b"".join(struct.pack("<I", w) for w in words)
    return raw.split(b"\0", 1)[0].decode("utf-8", "replace")


class Module:
    def __init__(self, words, path):
        if len(words) < 5 or words[0] != 0x07230203:
            raise SystemExit("build_shaders: %s is not SPIR-V" % path)
        self.names, self.member_names, self.decorations, self.member_decorations = {}, {}, {}, {}
        self.types, self.constants, self.variables = {}, {}, []
        i = 5
        while i < len(words):
            op, count = words[i] & 0xFFFF, words[i] >> 16
            if count == 0:
                raise SystemExit("build_shaders: %s: malformed SPIR-V" % path)
            a = words[i + 1:i + count]
            if op == OP_NAME:
                self.names[a[0]] = spirv_string(a[1:])
            elif op == OP_MEMBER_NAME:
                self.member_names[(a[0], a[1])] = spirv_string(a[2:])
            elif op == OP_DECORATE:
                self.decorations.setdefault(a[0], {})[a[1]] = list(a[2:])
            elif op == OP_MEMBER_DECORATE:
                self.member_decorations.setdefault((a[0], a[1]), {})[a[2]] = list(a[3:])
            elif OP_TYPE_BOOL <= op <= OP_TYPE_POINTER:
                self.types[a[0]] = (op, list(a[1:]))
            elif op == OP_CONSTANT:
                self.constants[a[1]] = list(a[2:])
            elif op == OP_VARIABLE:
                self.variables.append((a[1], a[0], a[2]))  # id, pointer type, storage class
            i += count

    def type_sig(self, tid):
        op, a = self.types[tid]
        if op == OP_TYPE_BOOL:
            return "bool"
        if op == OP_TYPE_INT:
            return "%s%d" % ("i" if a[1] else "u", a[0])
        if op == OP_TYPE_FLOAT:
            return "f%d" % a[0]
        if op == OP_TYPE_VECTOR:
            return "%s[%d]" % (self.type_sig(a[0]), a[1])
        if op == OP_TYPE_MATRIX:
            return "mat(%s)x%d" % (self.type_sig(a[0]), a[1])
        if op == OP_TYPE_ARRAY:
            stride = self.decorations.get(tid, {}).get(DEC_ARRAY_STRIDE, ["-"])[0]
            return "array(%s,%d,stride %s)" % (self.type_sig(a[0]), self.constants[a[1]][0], stride)
        if op == OP_TYPE_IMAGE:
            return "image(%s,%s)" % (self.type_sig(a[0]), ",".join(str(x) for x in a[1:]))
        if op == OP_TYPE_SAMPLER:
            return "sampler"
        if op == OP_TYPE_SAMPLED_IMAGE:
            return "sampled(%s)" % self.type_sig(a[0])
        if op == OP_TYPE_STRUCT:
            return "struct{%s}" % ";".join(self.member_sig(tid, m) for m in range(len(a)))
        if op == OP_TYPE_POINTER:
            return "ptr(%s)" % self.type_sig(a[1])
        return "op%d" % op

    def member_sig(self, tid, member):
        dec = self.member_decorations.get((tid, member), {})
        return "%s:%s@%s/%s" % (self.member_names.get((tid, member), "?"), self.type_sig(self.types[tid][1][member]),
                                dec.get(DEC_OFFSET, ["-"])[0], dec.get(DEC_MATRIX_STRIDE, ["-"])[0])

    def pointee(self, ptr_type):
        return self.types[ptr_type][1][1]

    def is_builtin(self, var_id, ptr_type):
        if DEC_BUILTIN in self.decorations.get(var_id, {}):
            return True
        t = self.pointee(ptr_type)
        while self.types[t][0] == OP_TYPE_ARRAY:
            t = self.types[t][1][0]
        if self.types[t][0] == OP_TYPE_STRUCT:
            return any(DEC_BUILTIN in self.member_decorations.get((t, m), {}) for m in range(len(self.types[t][1])))
        return False

    def interface(self, storage):
        """{name: (location, type signature)} for the stage's non-builtin variables of a storage class."""
        out = {}
        for vid, ptr, sc in self.variables:
            if sc != storage or self.is_builtin(vid, ptr):
                continue
            loc = self.decorations.get(vid, {}).get(DEC_LOCATION, [None])[0]
            out[self.names.get(vid, "%%%d" % vid)] = (loc, self.type_sig(self.pointee(ptr)))
        return out

    def resources(self):
        """{name: (set, binding, type signature)} for uniform blocks and samplers."""
        out = {}
        for vid, ptr, sc in self.variables:
            if sc not in (SC_UNIFORM_CONSTANT, SC_UNIFORM):
                continue
            dec = self.decorations.get(vid, {})
            t = self.pointee(ptr)
            name = self.names.get(vid) or self.names.get(t) or "%%%d" % vid
            out[name] = (dec.get(DEC_DESCRIPTOR_SET, [None])[0], dec.get(DEC_BINDING, [None])[0], self.type_sig(t))
        return out


def read_spirv(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) % 4:
        raise SystemExit("build_shaders: %s: size is not a multiple of 4" % path)
    return list(struct.unpack("<%dI" % (len(data) // 4), data))


def write_spirv(path, words):
    with open(path, "wb") as f:
        f.write(struct.pack("<%dI" % len(words), *words))


OP_FUNCTION, OP_FUNCTION_END, OP_DECORATE_ID, OP_DECORATE_STRING = 54, 56, 332, 5632


def strip_unused_io(words):
    """
    Remove Input and Output variables no function references, as spirv-opt's
    --remove-unused-interface-variables would. GL only makes statically used
    attributes and varyings active; glslang keeps every declared one in the
    entry point's interface, where Vulkan requires the pipeline to feed each
    vertex input. Any word in a function body that equals a variable's id
    counts as a use, so an error here can only keep a variable, never drop a
    used one.
    """
    insts, i = [], 5
    while i < len(words):
        count = words[i] >> 16
        if count == 0 or i + count > len(words):
            raise SystemExit("build_shaders: malformed SPIR-V instruction at word %d" % i)
        insts.append((i, count, words[i] & 0xFFFF))
        i += count

    io_vars, used, in_function = set(), set(), False
    for start, count, op in insts:
        if op == OP_FUNCTION:
            in_function = True
        if in_function:
            used.update(words[start + 1:start + count])
        elif op == OP_VARIABLE and words[start + 3] in (SC_INPUT, SC_OUTPUT):
            io_vars.add(words[start + 2])
        if op == OP_FUNCTION_END:
            in_function = False
    dead = io_vars - used
    if not dead:
        return words

    out = list(words[:5])
    for start, count, op in insts:
        a = words[start + 1:start + count]
        if op in (OP_NAME, OP_DECORATE, OP_DECORATE_ID, OP_DECORATE_STRING) and a[0] in dead:
            continue
        if op == OP_VARIABLE and a[1] in dead:
            continue
        if op == OP_ENTRY_POINT:
            n = 2
            while a[n] >> 24:  # the name ends in the first word whose top byte is 0
                n += 1
            a = a[:n + 1] + [x for x in a[n + 1:] if x not in dead]
            out.append(((len(a) + 1) << 16) | op)
            out.extend(a)
            continue
        out.extend(words[start:start + count])
    return out


def check_interfaces(vs, fs, attr_locations, attribs, attr_bits):
    """Problems (fatal) and notes (informational) for one linked pair."""
    problems, notes = [], []

    outputs = vs.interface(SC_OUTPUT)
    for name, (loc, sig) in sorted(fs.interface(SC_INPUT).items()):
        if name not in outputs:
            problems.append("fragment input '%s' has no vertex output" % name)
        elif outputs[name][0] != loc:
            problems.append("'%s' is location %s in the vertex stage and %s in the fragment stage" % (name, outputs[name][0], loc))
        elif outputs[name][1] != sig:
            problems.append("'%s' is %s in the vertex stage and %s in the fragment stage" % (name, outputs[name][1], sig))

    vres, fres = vs.resources(), fs.resources()
    for name in sorted(set(vres) & set(fres)):
        if vres[name] != fres[name]:
            problems.append("'%s' differs between stages: vertex %s, fragment %s" % (name, vres[name], fres[name]))
    slots = {}
    for res in (vres, fres):
        for name, (dset, binding, _) in res.items():
            if dset is None or binding is None:
                problems.append("'%s' has no descriptor set or binding" % name)
                continue
            other = slots.setdefault((dset, binding), name)
            if other != name:
                problems.append("'%s' and '%s' share set %d binding %d" % (other, name, dset, binding))
    block = vres.get(UNIFORM_BLOCK_NAME) or fres.get(UNIFORM_BLOCK_NAME)
    if block and (block[0], block[1]) != (0, 0):
        problems.append("the uniform block is at set %s binding %s, not 0/0" % (block[0], block[1]))

    for name, (loc, _) in sorted(vs.interface(SC_INPUT).items()):
        if name not in attr_locations:
            problems.append("vertex input '%s' is not a bound attribute" % name)
        elif loc != attr_locations[name]:
            problems.append("vertex input '%s' is at location %s, not %d" % (name, loc, attr_locations[name]))
        elif not (attribs & attr_bits[name]):
            notes.append("reads %s, which the C attribs mask leaves out" % name)
    return problems, notes


# =============================================================================
# Build
# =============================================================================

class Variant:
    def __init__(self, family, config, defines, vert_src, frag_src, attribs):
        self.family, self.config, self.defines = family, config, defines
        self.vert_src, self.frag_src, self.attribs = vert_src, frag_src, attribs
        self.vs = self.fs = None
        self.notes = []


def find_tool(names, explicit):
    """explicit, else the first of names in $VULKAN_SDK, else the first on PATH."""
    if explicit:
        return explicit
    sdk = os.environ.get("VULKAN_SDK")
    for name in names:
        exe = name + (".exe" if os.name == "nt" else "")
        for sub in ("Bin", "bin"):
            if sdk and os.path.isfile(os.path.join(sdk, sub, exe)):
                return os.path.join(sdk, sub, exe)
    for name in names:
        if shutil.which(name):
            return shutil.which(name)
    return None


def tool_version(glslang):
    try:
        r = subprocess.run([glslang, "--version"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
    except OSError as e:
        raise SystemExit("build_shaders: can't run %s: %s" % (glslang, e))
    first = r.stdout.strip().split("\n")[0] if r.stdout else ""
    return first.strip()


PREPROCESSED_VARYING = re.compile(r"^\s*layout\s*\(\s*location\s*=\s*\d+\s*\)\s*(?:\w+\s+)*?(in|out)\s+\w+\s+(\w+)\s*(?:\[[^\]]*\])?\s*;", re.M)
VARYING_DECL = re.compile(r"^\s*layout\s*\(\s*location\s*=\s*\d+\s*\)\s.*\bvarying\s.*?(\w+)\s*(?:\[[^\]]*\])?\s*;\s*$")


def run(cmd, cwd):
    r = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
    return r.returncode, r.stdout.strip()


def write_text(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def unfed_fragment_inputs(glslang, workdir):
    """
    Varyings this program's fragment stage declares but its vertex stage doesn't.
    The shared sources have some (lightall's var_ColorAmbient in lightmap and
    vertex-light programs). GL accepts them while unread; glslang 15 and Vulkan
    don't, so they are removed, and a fragment stage that reads one fails to compile.
    """
    declared = {}
    for stage, direction in (("vert", "out"), ("frag", "in")):
        rc, text = run([glslang, "-E", "s." + stage], workdir)
        if rc != 0:
            return None, text
        declared[stage] = {m.group(2) for m in PREPROCESSED_VARYING.finditer(text) if m.group(1) == direction}
    return sorted(declared["frag"] - declared["vert"]), None


def drop_varyings(src, names):
    lines = src.split("\n")
    for i, line in enumerate(lines):
        m = VARYING_DECL.match(line)
        if m and m.group(1) in names:
            lines[i] = ""
    return "\n".join(lines)


def compile_variant(v, workdir, glslang, spirv_val, attr_locations, attr_bits):
    os.makedirs(workdir, exist_ok=True)
    write_text(os.path.join(workdir, "s.vert"), v.vert_src)
    write_text(os.path.join(workdir, "s.frag"), v.frag_src)
    for name in ("vert.spv", "frag.spv"):
        path = os.path.join(workdir, name)
        if os.path.exists(path):
            os.remove(path)

    where = "%s/%s [%s] (sources in %s)" % (v.family, v.config, v.defines.replace("\n", "; ") or "no defines", workdir)
    dropped, err = unfed_fragment_inputs(glslang, workdir)
    if err is not None:
        return "glslangValidator -E failed for %s:\n%s" % (where, err)
    if dropped:
        write_text(os.path.join(workdir, "s.frag"), drop_varyings(v.frag_src, dropped))

    rc, log = run([glslang] + GLSLANG_ARGS + ["s.vert", "s.frag"], workdir)
    if rc != 0:
        if dropped:
            log += "\n(build_shaders removed the fragment inputs %s: the vertex stage doesn't output them)" % ", ".join(dropped)
        return "glslangValidator failed for %s:\n%s" % (where, log)

    for name in ("vert.spv", "frag.spv"):
        path = os.path.join(workdir, name)
        write_spirv(path, strip_unused_io(read_spirv(path)))

    if spirv_val:
        for name in ("vert.spv", "frag.spv"):
            rc, log = run([spirv_val, "--target-env", SPIRV_VAL_ENV, name], workdir)
            if rc != 0:
                return "spirv-val rejected %s of %s:\n%s" % (name, where, log)

    v.vs = read_spirv(os.path.join(workdir, "vert.spv"))
    v.fs = read_spirv(os.path.join(workdir, "frag.spv"))
    problems, v.notes = check_interfaces(Module(v.vs, "vert.spv"), Module(v.fs, "frag.spv"), attr_locations, v.attribs, attr_bits)
    if dropped:
        v.notes.append("declares fragment inputs the vertex stage doesn't output (removed): %s" % ", ".join(dropped))
    if problems:
        return "stage interfaces don't match for %s:\n  %s" % (where, "\n  ".join(problems))
    return None


def c_string(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '"'


def emit_c(path, signature, variants, constants):
    blobs, order = {}, []

    def blob_name(words):
        key = hashlib.sha256(struct.pack("<%dI" % len(words), *words)).hexdigest()
        if key not in blobs:
            blobs[key] = ("vk_spv%d" % len(blobs), words)
            order.append(key)
        return blobs[key][0]

    rows = []
    for v in variants:
        rows.append((v, blob_name(v.vs), blob_name(v.fs)))

    out = ["/* %s */" % signature,
           "/* Generated by code/renderervk/glsl/build_shaders.py. Do not edit or commit. */",
           "",
           '#include "vk_shaders.h"',
           ""]
    for key in order:
        name, words = blobs[key]
        out.append("static const uint32_t %s[%d] = {" % (name, len(words)))
        for i in range(0, len(words), 8):
            out.append("    " + ", ".join("0x%08xu" % w for w in words[i:i + 8]) + ",")
        out.append("};")
        out.append("")

    out.append("const vkShaderBinary_t vk_shaderBinaries[] = {")
    for v, vs, fs in rows:
        out.append("    { %s, %s,\n      %s,\n      %s, sizeof(%s), %s, sizeof(%s) }," %
                   (c_string(v.family), c_string(v.config), c_string(v.defines), vs, vs, fs, fs))
    out.append("};")
    out.append("const int vk_numShaderBinaries = %d;" % len(rows))
    out.append("")
    out.append("const vkShaderConstant_t vk_shaderConstants[] = {")
    for name, value in constants:
        out.append("    { %s, %d }," % (c_string(name), value))
    out.append("};")
    out.append("const int vk_numShaderConstants = %d;" % len(constants))
    out.append("")
    out.append("const vkShaderConfigCvar_t vk_shaderConfigCvars[] = {")
    num_cvars = 0
    for config in sorted(CONFIGS):
        for name in sorted(CONFIGS[config]):
            if name == "r_pbr":
                continue
            value = CONFIGS[config][name]
            text = c_float(value).rstrip("0").rstrip(".") if isinstance(value, float) else "%d" % value
            out.append("    { %s, %s, %s }," % (c_string(config), c_string(name), c_string(text)))
            num_cvars += 1
    out.append("};")
    out.append("const int vk_numShaderConfigCvars = %d;" % num_cvars)
    out.append("")

    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(out))
    os.replace(tmp, path)
    return len(blobs), sum(len(w) * 4 for _, w in blobs.values())


def input_files():
    files = [os.path.abspath(__file__), TR_LOCAL_H, VK_SHADERS_H]
    files += sorted(os.path.join(GLSL_DIR, f) for f in os.listdir(GLSL_DIR) if f.endswith(".glsl"))
    return files


def read_signature(path):
    try:
        with open(path, "r", encoding="utf-8") as f:
            return f.readline().strip()
    except OSError:
        return None


def main():
    ap = argparse.ArgumentParser(description="Compile renderervk's GLSL to SPIR-V and emit a C table.")
    ap.add_argument("--out", required=True, help="the C file to write")
    ap.add_argument("--glslang", help="glslangValidator to use (default: glslangValidator or glslang in $VULKAN_SDK/Bin, then PATH)")
    ap.add_argument("--spirv-val", help="spirv-val to use (default: next to glslangValidator, then PATH)")
    ap.add_argument("--no-validate", action="store_true", help="don't run spirv-val")
    ap.add_argument("--work", help="directory for intermediate files (default: <out>.work)")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1, help="parallel compiles")
    ap.add_argument("--force", action="store_true", help="rebuild even if the output is up to date")
    ap.add_argument("--list", action="store_true", help="print every program and its defines, then exit")
    ap.add_argument("--quiet", action="store_true", help="only print errors")
    args = ap.parse_args()

    out = os.path.abspath(args.out)
    work = os.path.abspath(args.work or out + ".work")

    # --- Enumerate ---
    enums = parse_enums(TR_LOCAL_H)
    attr_locations = {name: enums[idx] for name, idx in ATTRIBUTE_BINDINGS.items()}
    attr_bits = {name: 1 << enums[idx] for name, idx in ATTRIBUTE_BINDINGS.items()}
    header_names = [n for _, names in HEADER_CONSTANT_GROUPS for n in names]
    constants = [(n, enums[n]) for n in header_names]
    constants += sorted(((idx, enums[idx]) for idx in ATTRIBUTE_BINDINGS.values()), key=lambda c: c[1])
    const_map = dict(constants)

    sources, varyings = {}, {}
    variants, seen = [], {}
    for config in sorted(CONFIGS):
        cv = CONFIGS[config]
        config_defines = config_header_defines(cv)
        for p in enumerate_programs(enums, cv):
            stem = FAMILY_SOURCE.get(p.family, p.family)
            files = {st: os.path.join(GLSL_DIR, "%s_%s.glsl" % (stem, suffix)) for st, suffix in (("vert", "vp"), ("frag", "fp"))}
            if stem not in varyings:
                varyings[stem] = varying_table(files.values())
                for st, path in files.items():
                    sources[(stem, st)] = add_locations(strip_comments(read_text(path)), st, attr_locations, varyings[stem], path)

            defines = normalize_defines(p.extra + config_defines)
            key = (p.family, config, defines)
            if key in seen:
                if seen[key].attribs != p.attribs:
                    raise SystemExit("build_shaders: %s/%s has two attribute sets for [%s]" % (p.family, config, defines))
                continue

            fbuf = "r_FBufScale" in sources[(stem, "vert")] + sources[(stem, "frag")]
            src = {st: stage_header(st, p.extra, const_map, config_defines, fbuf) + sources[(stem, st)] + "\n" for st in files}
            seen[key] = Variant(p.family, config, defines, src["vert"], src["frag"], p.attribs)
            variants.append(seen[key])
    variants.sort(key=lambda v: (v.family, v.config, v.defines))

    if args.list:
        for v in variants:
            print("%s %s attribs=0x%04x\n    %s" % (v.family, v.config, v.attribs, v.defines.replace("\n", "\n    ") or "(none)"))
        print("%d programs" % len(variants))
        return 0

    # --- Up to date? ---
    glslang = find_tool(("glslangValidator", "glslang"), args.glslang)  # release archives ship only "glslang"
    if not glslang:
        raise SystemExit("build_shaders: glslangValidator not found. Install glslang or the Vulkan SDK and pass --glslang "
                         "(make: GLSLANG=..., msbuild: /p:VkShaderGlslang=...), or build without the Vulkan renderer "
                         "(make: BUILD_RENDERER_VULKAN=0)")
    spirv_val = None
    if not args.no_validate:
        beside = os.path.join(os.path.dirname(glslang), "spirv-val" + (".exe" if os.name == "nt" else ""))
        spirv_val = args.spirv_val or (beside if os.path.isfile(beside) else find_tool(("spirv-val",), None))
        if not spirv_val:
            # printed even with --quiet: an unvalidated build should never look like a validated one
            sys.stderr.write("build_shaders: warning: spirv-val not found, so the SPIR-V is not validated "
                             "(install SPIRV-Tools, pass --spirv-val, or --no-validate to silence this)\n")

    signature = "build_shaders: %s; %s" % (tool_version(glslang), " ".join(GLSLANG_ARGS))
    if not args.force and os.path.isfile(out) and read_signature(out) == "/* %s */" % signature:
        newest = max(os.path.getmtime(f) for f in input_files())
        if os.path.getmtime(out) >= newest:
            if not args.quiet:
                print("build_shaders: %s is up to date" % out)
            return 0

    # --- Compile ---
    start = time.time()
    if not args.quiet:
        print("build_shaders: compiling %d programs with %s (%s)%s" %
              (len(variants), glslang, tool_version(glslang), "" if spirv_val else ", spirv-val not found or disabled"))
    errors = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futures = [pool.submit(compile_variant, v, os.path.join(work, "%03d-%s-%s" % (i, v.family, v.config)),
                               glslang, spirv_val, attr_locations, attr_bits)
                   for i, v in enumerate(variants)]
        for f in futures:
            err = f.result()
            if err:
                errors.append(err)
    if errors:
        for e in errors[:10]:
            sys.stderr.write("error: %s\n\n" % e)
        if len(errors) > 10:
            sys.stderr.write("... and %d more\n" % (len(errors) - 10))
        sys.stderr.write("build_shaders: %d of %d programs failed\n" % (len(errors), len(variants)))
        return 1

    os.makedirs(os.path.dirname(out), exist_ok=True)
    nblobs, nbytes = emit_c(out, signature, variants, constants)

    if not args.quiet:
        counts = {}
        for v in variants:
            counts[(v.family, v.config)] = counts.get((v.family, v.config), 0) + 1
        for family in sorted({f for f, _ in counts}):
            print("  %-13s %s" % (family, ", ".join("%s %d" % (c, counts[(family, c)]) for c in sorted(CONFIGS) if (family, c) in counts)))
        notes = {}
        for v in variants:
            for n in v.notes:
                notes["%s %s" % (v.family, n)] = notes.get("%s %s" % (v.family, n), 0) + 1
        for n in sorted(notes):
            print("  note: %s (%d programs)" % (n, notes[n]))
        print("build_shaders: wrote %s: %d programs, %d unique SPIR-V modules, %d bytes, %.1f s" %
              (out, len(variants), nblobs, nbytes, time.time() - start))
    return 0


if __name__ == "__main__":
    sys.exit(main())
