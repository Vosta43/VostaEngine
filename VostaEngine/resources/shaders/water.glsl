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

    gl_Position = u_ViewProj * world;
}

#shader fragment
#version 460 core

in vec3 v_Normal;

uniform vec3  u_Color;
uniform float u_Opacity;
uniform vec3  u_SunDirection;

layout(location = 0) out vec4 o_Color;

void main() {
    vec3 N = normalize(v_Normal);
    // Seen from below the sheet's normal points away from the viewer; flipping it
    // keeps the lighting consistent with the visible side.
    if (!gl_FrontFacing) N = -N;

    // Placeholder surface: enough N.L to read the wave shape. Fresnel, colour by
    // water thickness and specular are the next stage of the water note.
    const float ndl = max(dot(N, normalize(u_SunDirection)), 0.0);
    const vec3 color = u_Color * (0.55 + 0.45 * ndl);

    o_Color = vec4(color, u_Opacity);
}
