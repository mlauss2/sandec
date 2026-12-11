/* conversion of RetroArch's crt-lottes shader to glsl for SDL3 GPU */
#version 450

layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 frag_color;

layout(set = 2, binding = 0) uniform sampler2D u_tex;

layout(set = 3, binding = 0, std140) uniform CrtParams {
	vec2 tex_size;
	vec2 out_size;
};

/* RetroArch crt-lottes parameters */
const float hardScan      = -8.0;	/* -8.0 soft .. -16.0 hard */
const float hardPix       = -3.0;	/* -2.0 soft .. -4.0 sharp */
const float warpX         = 0.011;	/* 0.0 = flat */
const float warpY         = 0.021;	/* 0.0 = flat */
const float maskDark      = 0.5;
const float maskLight     = 1.5;
const int   shadowMask    = 2;		/* 0=off, 1=TV, 2=grille, 3=VGA stretched, 4=VGA */
const float brightBoost   = 1.0;
const float hardBloomPix  = -1.5;
const float hardBloomScan = -2.0;
const float bloomAmount   = 0.15;
const float shape         = 2.0;

float to_linear1(float c)
{
	return (c <= 0.04045) ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

vec3 to_linear(vec3 c)
{
	return vec3(to_linear1(c.r), to_linear1(c.g), to_linear1(c.b));
}

float to_srgb1(float c)
{
	return (c < 0.0031308) ? c * 12.92 : 1.055 * pow(c, 0.41666) - 0.055;
}

vec3 to_srgb(vec3 c)
{
	return vec3(to_srgb1(c.r), to_srgb1(c.g), to_srgb1(c.b));
}

vec3 fetch(vec2 pos, vec2 off)
{
	pos = (floor(pos * tex_size + off) + vec2(0.5)) / tex_size;
	if (max(abs(pos.x - 0.5), abs(pos.y - 0.5)) > 0.5)
		return vec3(0.0);
	return to_linear(texture(u_tex, pos).rgb);
}

vec2 dist(vec2 pos)
{
	pos = pos * tex_size;
	return -((pos - floor(pos)) - vec2(0.5));
}

float gaus(float pos, float scale)
{
	return exp2(scale * pow(abs(pos), shape));
}

vec3 horz3(vec2 pos, float off)
{
	vec3 b = fetch(pos, vec2(-1.0, off));
	vec3 c = fetch(pos, vec2( 0.0, off));
	vec3 d = fetch(pos, vec2( 1.0, off));
	float dst = dist(pos).x;
	float wb = gaus(dst - 1.0, hardPix);
	float wc = gaus(dst + 0.0, hardPix);
	float wd = gaus(dst + 1.0, hardPix);
	return (b * wb + c * wc + d * wd) / (wb + wc + wd);
}

vec3 horz5(vec2 pos, float off)
{
	vec3 a = fetch(pos, vec2(-2.0, off));
	vec3 b = fetch(pos, vec2(-1.0, off));
	vec3 c = fetch(pos, vec2( 0.0, off));
	vec3 d = fetch(pos, vec2( 1.0, off));
	vec3 e = fetch(pos, vec2( 2.0, off));
	float dst = dist(pos).x;
	float wa = gaus(dst - 2.0, hardPix);
	float wb = gaus(dst - 1.0, hardPix);
	float wc = gaus(dst + 0.0, hardPix);
	float wd = gaus(dst + 1.0, hardPix);
	float we = gaus(dst + 2.0, hardPix);
	return (a * wa + b * wb + c * wc + d * wd + e * we) /
	       (wa + wb + wc + wd + we);
}

vec3 horz7(vec2 pos, float off)
{
	vec3 a = fetch(pos, vec2(-3.0, off));
	vec3 b = fetch(pos, vec2(-2.0, off));
	vec3 c = fetch(pos, vec2(-1.0, off));
	vec3 d = fetch(pos, vec2( 0.0, off));
	vec3 e = fetch(pos, vec2( 1.0, off));
	vec3 f = fetch(pos, vec2( 2.0, off));
	vec3 g = fetch(pos, vec2( 3.0, off));
	float dst = dist(pos).x;
	float wa = gaus(dst - 3.0, hardBloomPix);
	float wb = gaus(dst - 2.0, hardBloomPix);
	float wc = gaus(dst - 1.0, hardBloomPix);
	float wd = gaus(dst + 0.0, hardBloomPix);
	float we = gaus(dst + 1.0, hardBloomPix);
	float wf = gaus(dst + 2.0, hardBloomPix);
	float wg = gaus(dst + 3.0, hardBloomPix);
	return (a * wa + b * wb + c * wc + d * wd + e * we + f * wf + g * wg) /
	       (wa + wb + wc + wd + we + wf + wg);
}

float scan(vec2 pos, float off)
{
	float dst = dist(pos).y;
	return gaus(dst + off, hardScan);
}

float bloom_scan(vec2 pos, float off)
{
	float dst = dist(pos).y;
	return gaus(dst + off, hardBloomScan);
}

vec3 tri(vec2 pos)
{
	vec3 a = horz3(pos, -1.0);
	vec3 b = horz5(pos,  0.0);
	vec3 c = horz3(pos,  1.0);
	float wa = scan(pos, -1.0);
	float wb = scan(pos,  0.0);
	float wc = scan(pos,  1.0);
	return a * wa + b * wb + c * wc;
}

vec3 bloom(vec2 pos)
{
	vec3 a = horz5(pos, -2.0);
	vec3 b = horz7(pos, -1.0);
	vec3 c = horz7(pos,  0.0);
	vec3 d = horz7(pos,  1.0);
	vec3 e = horz5(pos,  2.0);
	float wa = bloom_scan(pos, -2.0);
	float wb = bloom_scan(pos, -1.0);
	float wc = bloom_scan(pos,  0.0);
	float wd = bloom_scan(pos,  1.0);
	float we = bloom_scan(pos,  2.0);
	return a * wa + b * wb + c * wc + d * wd + e * we;
}

vec2 warp(vec2 pos)
{
	pos = pos * 2.0 - 1.0;
	pos *= vec2(1.0 + (pos.y * pos.y) * warpX,
		    1.0 + (pos.x * pos.x) * warpY);
	return pos * 0.5 + 0.5;
}

vec3 mask(vec2 pos)
{
	vec3 m = vec3(maskDark);

	if (shadowMask == 1) {
		float line = maskLight;
		float odd = 0.0;
		if (fract(pos.x / 6.0) < 0.5)
			odd = 1.0;
		if (fract((pos.y + odd) / 2.0) < 0.5)
			line = maskDark;
		pos.x = fract(pos.x / 3.0);
		if (pos.x < 0.333)
			m.r = maskLight;
		else if (pos.x < 0.666)
			m.g = maskLight;
		else
			m.b = maskLight;
		m *= line;
	} else if (shadowMask == 2) {
		pos.x = fract(pos.x / 3.0);
		if (pos.x < 0.333)
			m.r = maskLight;
		else if (pos.x < 0.666)
			m.g = maskLight;
		else
			m.b = maskLight;
	} else if (shadowMask == 3) {
		pos.x += pos.y * 3.0;
		pos.x = fract(pos.x / 6.0);
		if (pos.x < 0.333)
			m.r = maskLight;
		else if (pos.x < 0.666)
			m.g = maskLight;
		else
			m.b = maskLight;
	} else if (shadowMask == 4) {
		pos = floor(pos * vec2(1.0, 0.5));
		pos.x += pos.y * 3.0;
		pos.x = fract(pos.x / 6.0);
		if (pos.x < 0.333)
			m.r = maskLight;
		else if (pos.x < 0.666)
			m.g = maskLight;
		else
			m.b = maskLight;
	} else {
		m = vec3(1.0);
	}

	return m;
}

void main()
{
	vec2 pos = warp(v_uv);
	vec3 col = tri(pos);
	col += bloom(pos) * bloomAmount;
	if (shadowMask > 0)
		col *= mask(gl_FragCoord.xy);
	col *= brightBoost;
	frag_color = vec4(to_srgb(clamp(col, 0.0, 1.0)), 1.0) * v_color;
}
