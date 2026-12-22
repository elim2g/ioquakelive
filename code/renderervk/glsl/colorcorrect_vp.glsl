// Fullscreen triangle for the final colour-correction pass (renderervk only).
// No vertex input: the three corners come from gl_VertexIndex.

varying vec2   var_Tex1;


void main()
{
	vec2 corner = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);

	gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);

	// the source is stored bottom row first, as in GL; the window is top row first
	var_Tex1 = vec2(corner.x, 1.0 - corner.y);
}
