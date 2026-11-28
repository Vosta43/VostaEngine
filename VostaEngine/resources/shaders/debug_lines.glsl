#shader vertex
#version 460 core
layout(location = 0) in vec3 a_Position;
layout(location = 1) in vec3 a_Color;

uniform mat4 u_ViewProj;

out vec3 v_Color;

void main() {
    v_Color = a_Color;
    gl_Position = u_ViewProj * vec4(a_Position, 1.0);
}

#shader fragment
#version 460 core
in vec3 v_Color;
out vec4 FragColor;

void main() {
    FragColor = vec4(v_Color, 1.0);
}
