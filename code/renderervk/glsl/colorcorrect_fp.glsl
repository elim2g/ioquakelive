// Final colour correction (renderervk only): gamma and contrast in the shader,
// as Quake Live does instead of the hardware gamma ramp:
//   out = 0.5 + contrast * (overbright * pow(c, 1 / gamma) - 0.5)
// u_ColorCorrect = (1 / gamma, overbright, contrast, unused).

uniform sampler2D u_TextureMap;
uniform vec4      u_ColorCorrect;

varying vec2      var_Tex1;


void main()
{
	vec3 color = texture2D(u_TextureMap, var_Tex1).rgb;

	color = u_ColorCorrect.y * pow(color, vec3(u_ColorCorrect.x));
	color = mix(vec3(0.5), color, u_ColorCorrect.z);

	gl_FragColor = vec4(color, 1.0);
}
