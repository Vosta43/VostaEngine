#shader vertex
#version 460 core

layout(location = 0) in vec3 a_Position;
layout(location = 1) in vec2 a_TexCoord;
layout(location = 2) in vec3 a_Normal;
layout(location = 3) in vec3 a_Tangent;

uniform mat4  u_Model;
uniform mat4  u_ViewProj;
uniform float u_Time;
uniform vec2  u_Size;

const int kMaxWaves = 8;
uniform int   u_WaveCount;
uniform vec3  u_WaveDir[kMaxWaves];   // xy = unit direction in xz, z = wavenumber k
uniform vec3  u_WaveAmp[kMaxWaves];   // x = amplitude, y = angular frequency, z = phase
uniform float u_WaveQ[kMaxWaves];     // steepness factor, normalised so sum(Q*k*A) <= 1

out vec3 v_Normal;
out vec3 v_WorldPos;

void main() {
    // The grid is unit-sized, so the authored extent scales the rest position
    // here. Displacement then happens in metres, independent of that extent.
    vec2 P0 = a_Position.xz * u_Size;

    vec3 disp = vec3(0.0);
    vec3 tx = vec3(1.0, 0.0, 0.0);   // dP/dx0
    vec3 tz = vec3(0.0, 0.0, 1.0);   // dP/dz0

    for (int i = 0; i < kMaxWaves; ++i) {
        if (i >= u_WaveCount) break;

        const vec3  d = u_WaveDir[i];
        const vec3  a = u_WaveAmp[i];
        const float q = u_WaveQ[i];

        const float theta = d.z * dot(d.xy, P0) - a.y * u_Time + a.z;
        const float s = sin(theta);
        const float c = cos(theta);

        disp.x += q * a.x * d.x * c;
        disp.z += q * a.x * d.y * c;
        disp.y += a.x * s;

        // d(theta)/dx0 = k*D.x, d(theta)/dz0 = k*D.z. The tangents are the sum of
        // each wave's derivative, so one pass over the set covers both.
        const float ka = d.z * a.x;
        tx += vec3(-q * ka * d.x * d.x * s,  ka * d.x * c, -q * ka * d.x * d.y * s);
        tz += vec3(-q * ka * d.x * d.y * s,  ka * d.y * c, -q * ka * d.y * d.y * s);
    }

    const vec3 local = vec3(P0.x, 0.0, P0.y) + disp;
    const vec4 world = u_Model * vec4(local, 1.0);

    // Analytic normal: cross(tz, tx) is +Y on the undisturbed sheet.
    v_Normal = normalize(mat3(u_Model) * normalize(cross(tz, tx)));
    v_WorldPos = world.xyz;

    gl_Position = u_ViewProj * world;
}

#shader fragment
#version 460 core

in vec3 v_Normal;
in vec3 v_WorldPos;

uniform sampler2D   u_SceneDepth;
uniform samplerCube u_EnvMap;
uniform mat4  u_InvViewProj;
uniform vec3  u_CameraPos;
uniform vec3  u_SunDirection;

// Detail-normal layer: two tiling normal maps scroll at different scales and
// directions over the surface. Their slopes tilt the geometric normal where the
// vertex grid is too coarse to carry the fine ripple.
uniform sampler2D u_DetailNormal0;
uniform sampler2D u_DetailNormal1;
uniform float     u_Time;          // shared with the vertex stage; drives scroll
uniform float     u_DetailStrength;
uniform float     u_DetailTiling;  // tiles per metre
uniform vec2      u_DetailScroll0; // tiles per second
uniform vec2      u_DetailScroll1;
uniform vec2      u_DetailFade;    // (start, end) metres

uniform vec3  u_ShallowColor;
uniform vec3  u_DeepColor;
uniform float u_Clarity;      // Beer-Lambert extinction, 1/m
uniform float u_DepthFade;    // metres over which the shore alpha fades out
uniform float u_BaseOpacity;
uniform float u_Roughness;    // GGX alpha (roughness^2); low = glossy water

layout(location = 0) out vec4 o_Color;

const float kPi = 3.14159265;
const float kF0 = 0.02;       // water reflectance at normal incidence

// Reverse-Z / 0..1 clip space: the stored depth IS the NDC z. Same convention as
// pbrlighting.glsl so the water thickness lines up with the lit scene.
vec3 reconstructWorldPos(vec2 uv, float depth) {
    vec4 ndc = vec4(uv * 2.0 - 1.0, depth, 1.0);
    vec4 world = u_InvViewProj * ndc;
    return world.xyz / world.w;
}

// GGX specular for the sun, with the N.L cosine folded into the result so the
// caller can add it straight onto the reflected half.
vec3 sunSpecular(vec3 N, vec3 V, vec3 L, float roughness) {
    vec3  H  = normalize(V + L);
    float nh = max(dot(N, H), 0.0);
    float nv = max(dot(N, V), 1e-4);
    float nl = max(dot(N, L), 0.0);

    float a  = roughness * roughness;
    float a2 = a * a;
    float denom = nh * nh * (a2 - 1.0) + 1.0;
    float D = a2 / (kPi * denom * denom);

    float k = a * 0.5;
    float G = (nl / (nl * (1.0 - k) + k)) * (nv / (nv * (1.0 - k) + k));

    float fh = kF0 + (1.0 - kF0) * pow(1.0 - max(dot(H, V), 0.0), 5.0);

    return vec3(D * G * fh / (4.0 * nv * max(nl, 1e-4)) * nl);
}

void main() {
    vec3 N = normalize(v_Normal);
    vec3 toCam = u_CameraPos - v_WorldPos;
    float camDist = length(toCam);
    vec3 V = toCam / max(camDist, 1e-4);
    // Seen from below, the sheet's normal points away from the viewer; flipping it
    // keeps lighting consistent with the visible side.
    if (!gl_FrontFacing) N = -N;

    // Detail ripples: two aperiodic normal maps scroll across the surface. The
    // sheet is near-horizontal, so the tangent plane is world XZ and the sampled
    // slopes tilt the normal there. Fading with distance keeps far water from
    // shimmering its high frequencies into a moire grid.
    float detailFade = 1.0 - smoothstep(u_DetailFade.x, u_DetailFade.y, camDist);
    vec2  wuv  = v_WorldPos.xz * u_DetailTiling;
    vec3  n0   = texture(u_DetailNormal0, wuv + u_Time * u_DetailScroll0).xyz * 2.0 - 1.0;
    vec3  n1   = texture(u_DetailNormal1, wuv * 1.9 + u_Time * u_DetailScroll1).xyz * 2.0 - 1.0;
    vec2  slope = (n0.xy + n1.xy) * (u_DetailStrength * detailFade);
    N = normalize(N + vec3(slope.x, 0.0, slope.y));

    float ndotv = max(dot(N, V), 0.0);

    // Water thickness = distance to the opaque surface behind this fragment minus
    // the distance to the fragment itself. Reverse-Z clears depth to 0, meaning no
    // opaque surface behind the water — open sea, not zero depth. Saturate the
    // column there so the sheet reads as deep water instead of fading to nothing
    // when it is the only thing over the sky.
    vec2  uv    = gl_FragCoord.xy / vec2(textureSize(u_SceneDepth, 0));
    float depth = texture(u_SceneDepth, uv).r;
    float dWater = length(v_WorldPos - u_CameraPos);
    float thickness;
    if (depth > 0.0) {
        float dScene = length(reconstructWorldPos(uv, depth) - u_CameraPos);
        thickness = max(dScene - dWater, 0.0);
    } else {
        thickness = 1e4;
    }

    // Body colour: shallow -> deep over a Beer-Lambert path length.
    float bodyMix   = 1.0 - exp(-u_Clarity * thickness);
    vec3  bodyColor = mix(u_ShallowColor, u_DeepColor, bodyMix);

    // Fresnel (Schlick) splits the reflected half from the transmitted body.
    float fres = kF0 + (1.0 - kF0) * pow(1.0 - ndotv, 5.0);

    vec3 R = reflect(-V, N);
    // Specular reflection from the prefiltered sky environment. The cubemap is
    // baked from whatever sky the scene has (a skybox, or the analytic
    // atmosphere), prefiltered across roughness mips, so a glossy surface samples
    // a blurred reflection and a mirror one the sharp sky. The direct sun is
    // added on top below.
    vec3 reflected = textureLod(u_EnvMap, R, u_Roughness * 4.0).rgb;

    vec3 spec = sunSpecular(N, V, normalize(u_SunDirection), u_Roughness);

    vec3 color = fres * (reflected + spec) + (1.0 - fres) * bodyColor;

    // Opacity: opaque at grazing, see-through looking down, fading to zero in the
    // last `depthFade` metres so the shoreline is soft.
    float alpha = mix(u_BaseOpacity, 1.0, fres);
    alpha *= clamp(thickness / max(u_DepthFade, 1e-3), 0.0, 1.0);

    o_Color = vec4(color, alpha);
}
