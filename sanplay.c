/*
 * SDL3-based SAN video player.
 *
 * (c) 2024-2026 Manuel Lauss <manuel.lauss@gmail.com>
 *
 * SPDX-License-Identifier: MPL-2.0
 */

/* for glsl shaders, read https://wiki.libsdl.org/SDL3/SDL_CreateGPUShader
 *  especially the notes section about GPU shaders.
 */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "sandec.h"

#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_render.h>
#include <SDL3/SDL_audio.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <unistd.h>
#endif

#ifdef HAVE_SHADERC
#include <shaderc/shaderc.h>
#endif

#ifdef HAVE_ZLIB
#include <zlib.h>
#define FOPEN(a, b)	gzopen(a, b)
#define FCLOSE(a)	gzclose(a)
#define FREAD(a, b, c)	gzread(a, b, c)
#define IOHDL		gzFile
#else
#define FOPEN(a, b)	fopen(a, b)
#define FCLOSE(a)	fclose(a)
#define FREAD(a, b, c)	fread(b, 1, c, a)
#define IOHDL		FILE *
#endif

/* stack up 8 shaders */
#define MAX_SHADERS	8

#ifdef __EMSCRIPTEN__
enum ems_toggle_id {
	EMS_TOGGLE_PAUSE = 0,
	EMS_TOGGLE_FULLSCREEN,
	EMS_TOGGLE_INTERP,
	EMS_TOGGLE_ANIMV1FULL,
	EMS_TOGGLE_STATUS,
	EMS_TOGGLE_STATUS_CORNER,
	EMS_TOGGLE_GRID,
	EMS_TOGGLE_GRID_CORNER,
	EMS_TOGGLE_DBG,
};

enum ems_action_id {
	EMS_ACT_STEP = 0,
	EMS_ACT_NEXT,
	EMS_ACT_STOP,
};

#define EMS_UI_PAUSED		(1U << 0)
#define EMS_UI_FULLSCREEN	(1U << 1)
#define EMS_UI_INTERP		(1U << 2)
#define EMS_UI_ANIMV1FULL	(1U << 3)
#define EMS_UI_STATUS		(1U << 4)
#define EMS_UI_STATUS_CORNER	(1U << 5)
#define EMS_UI_GRID		(1U << 6)
#define EMS_UI_GRID_CORNER	(1U << 7)
#define EMS_UI_DBG		(1U << 8)
#define EMS_UI_RUNNING		(1U << 9)
#endif

struct shader_ubo {
	float tex_w;
	float tex_h;
	float out_w;
	float out_h;
};

struct shader_inst {
	SDL_GPUShader *shader;
	SDL_GPURenderState *state;
	const char *path;		/* filename for reloading */
};

struct playpriv {
	IOHDL fhdl;
	SDL_Renderer *ren;
	SDL_Window *win;

	SDL_Surface *surf;
	SDL_Texture *tex;
	SDL_PixelFormat texfmt;
	int tex_conv;
	int have_newimg;
	char *dbg_text;

	SDL_AudioStream *as;

	uint16_t pxw;
	uint16_t pxh;
	uint16_t winw;
	uint16_t winh;
	uint16_t texw;
	uint16_t texh;

	uint32_t vbufsize;
	uint64_t next_disp_us;
	uint64_t frame_dur_us;
	uint64_t ptick_us;
	unsigned char *vbuf;
	uint32_t subid;
	int32_t currfrme;
	int32_t maxfrme;
	int32_t animver;

	int err;
	int fullscreen;
	int nextmult;
	int prevmult;
	int texsmooth;
	int paused;
	int animv1full;
	int autopause;

	int grid_on;
	int grid_color;
	int grid_corner;	/* 0 = bottom-right (default), 1 = top-left */

	int status_on;
	int status_color;
	int status_corner;	/* 0 = bottom-right (default), 1 = top-right */

	int dbg_on;
	int dbg_color;
	int dbg_line;
	int dbg_lines;
	int dbg_con;		/* curr dbg text already printed on stdout */

	int mouse_x;
	int mouse_y;
	int mouse_valid;

	int renmode;		/* SDL render mode logical presentation */

	/* shader stuff */
	struct shader_inst shaders[MAX_SHADERS];
	int shader_cnt;			/* how many shaders are stacked */
	int shader_on;			/* 0 = disabled, 1 = enabled */
	SDL_GPUDevice *shader_gpu;
	SDL_Texture *shader_tex[2];
	uint16_t shader_rtw;
	uint16_t shader_rth;

	/* Timer / custom event state */
	uint32_t ev_frame;
	uint32_t ev_drain;
	SDL_TimerID frame_timer;
	SDL_TimerID drain_timer;
	int32_t timer_gen;

	/* App / playlist state */
	int argc;
	char **argv;
	int arg_idx;
	void *sanctx;
	struct sanio sio;
	int speedmode;
	int verbose;
	int sdl_inited;
	int mortimermode;
	int running;
	int parserdone;
	int draining_audio;
	int last_ret;
	uint64_t ren_us;
	uint64_t dec_us;

#ifdef __EMSCRIPTEN__
	char **ems_q;
	int ems_q_cnt;
	int ems_q_cap;
	int ems_q_idx;
	char *ems_tmp_path;
	int ems_idle_dirty;
	uint32_t ems_ui_sig;
#endif
};

/* make PIXELART the default, since it looks *MUCH* better in fullscreen
 * (i.e. non-linear scaling).  Esp noticeable with the chessboard-pattern back-
 * ground in many videos of "Making Magic" on my hidpi laptop display/radeon igpu.
 */
#define SMODES_CNT	3
static const SDL_ScaleMode smodes[SMODES_CNT] = {
	SDL_SCALEMODE_PIXELART,
	SDL_SCALEMODE_NEAREST,
	SDL_SCALEMODE_LINEAR
};
static const char smodes_c[SMODES_CNT] = { 'P', 'N', 'L' };

/* selectable grays for the grid */
static const SDL_Color grid_colors[5] = {
	{   0,   0,   0, SDL_ALPHA_OPAQUE },
	{  64,  64,  64, SDL_ALPHA_OPAQUE },
	{ 127, 127, 127, SDL_ALPHA_OPAQUE },
	{ 192, 192, 192, SDL_ALPHA_OPAQUE },
	{ 255, 255, 255, SDL_ALPHA_OPAQUE },
};

#define RMODES_CNT	5
static const SDL_RendererLogicalPresentation rmodes[RMODES_CNT] = {
	SDL_LOGICAL_PRESENTATION_LETTERBOX,
	SDL_LOGICAL_PRESENTATION_INTEGER_SCALE,
	SDL_LOGICAL_PRESENTATION_STRETCH,
	SDL_LOGICAL_PRESENTATION_OVERSCAN,
	SDL_LOGICAL_PRESENTATION_DISABLED
};
static const char rmodes_c[RMODES_CNT] = { 'L', 'I', 'S', 'O', 'D' };

static int render_frame(struct playpriv *p, int flip);

#ifdef __EMSCRIPTEN__
static struct playpriv *ems_playpriv;

EM_JS(int, ems_is_fullscreen, (void), {
	if (typeof document === 'undefined')
		return 0;
	return (document.fullscreenElement || document.webkitFullscreenElement) ? 1 : 0;
})

EM_JS(void, ems_enter_fullscreen, (void), {
	var c = (typeof Module !== 'undefined' && Module['canvas']) ||
		(typeof document !== 'undefined' && document.querySelector('canvas'));
	if (!c)
		return;
	var fn = c.requestFullscreen || c.webkitRequestFullscreen;
	if (fn) {
		try {
			var r = fn.call(c);
			if (r && typeof r.catch === 'function')
				r.catch(function() {});
		} catch (e) {}
	}
})

EM_JS(void, ems_exit_fullscreen, (void), {
	if (typeof document === 'undefined')
		return;
	if (!document.fullscreenElement && !document.webkitFullscreenElement)
		return;
	var fn = document.exitFullscreen || document.webkitExitFullscreen;
	if (fn) {
		try {
			var r = fn.call(document);
			if (r && typeof r.catch === 'function')
				r.catch(function() {});
		} catch (e) {}
	}
})

EM_JS(void, ems_js_sync_ui, (int flags, int scale, int smooth, int aspect), {
	if (typeof window !== 'undefined' && typeof window.__sanplay_sync_ui === 'function')
		window.__sanplay_sync_ui(flags, scale, smooth, aspect);
})

static void ems_sync_ui(struct playpriv *p)
{
	uint32_t flags = 0;
	uint32_t sig;
	int scale;

	if (!p)
		return;

	if (p->paused)
		flags |= EMS_UI_PAUSED;
	if (p->fullscreen)
		flags |= EMS_UI_FULLSCREEN;
	if (p->sio.flags & SANDEC_FLAG_DO_FRAME_INTERPOLATION)
		flags |= EMS_UI_INTERP;
	if (p->animv1full)
		flags |= EMS_UI_ANIMV1FULL;
	if (p->status_on)
		flags |= EMS_UI_STATUS;
	if (p->status_corner)
		flags |= EMS_UI_STATUS_CORNER;
	if (p->grid_on)
		flags |= EMS_UI_GRID;
	if (p->grid_corner)
		flags |= EMS_UI_GRID_CORNER;
	if (p->dbg_on)
		flags |= EMS_UI_DBG;
	if (p->running)
		flags |= EMS_UI_RUNNING;

	scale = p->prevmult > 0 ? p->prevmult : 1;
	sig = flags |
	      ((uint32_t)(scale & 0xf) << 16) |
	      ((uint32_t)(p->texsmooth & 0xf) << 20) |
	      ((uint32_t)(p->renmode & 0xf) << 24);
	if (sig == p->ems_ui_sig)
		return;

	p->ems_ui_sig = sig;
	ems_js_sync_ui((int)flags, scale, p->texsmooth, p->renmode);
}

EM_JS(void, ems_js_set_status_line, (const char *str), {
	if (typeof window !== 'undefined' &&
		typeof window.__sanplay_set_status_line === 'function')
		window.__sanplay_set_status_line(UTF8ToString(str));
})

#endif

static void set_fullscreen(struct playpriv *p, int enable)
{
	if (!p->win)
		return;

#ifdef __EMSCRIPTEN__
	if (enable) {
		if (ems_is_fullscreen()) {
			p->fullscreen = 1;
			ems_sync_ui(p);
			return;
		}
		if (SDL_GetWindowFlags(p->win) & SDL_WINDOW_FULLSCREEN)
			SDL_SetWindowFullscreen(p->win, false);
		if (!SDL_SetWindowFullscreen(p->win, true))
			ems_enter_fullscreen();
	} else {
		SDL_SetWindowFullscreen(p->win, false);
		ems_exit_fullscreen();
		p->fullscreen = 0;
		SDL_ShowCursor();
		if (p->tex) {
			p->nextmult = p->prevmult > 0 ? p->prevmult : 1;
			render_frame(p, 0);
		} else {
			SDL_SetWindowSize(p->win, 640, 400);
			p->winw = 640;
			p->winh = 400;
			p->ems_idle_dirty = 1;
		}
		ems_sync_ui(p);
	}
#else
	SDL_SetWindowFullscreen(p->win, enable ? true : false);
#endif
}

static inline uint64_t now_us(void)
{
	return SDL_GetTicksNS() / 1000ULL;
}

static void free_shaders(struct playpriv *p)
{
	int i;

	for (i = 0; i < p->shader_cnt; i++) {
		if (p->shaders[i].state) {
			SDL_DestroyGPURenderState(p->shaders[i].state);
			p->shaders[i].state = NULL;
		}
		if (p->shaders[i].shader && p->shader_gpu) {
			SDL_ReleaseGPUShader(p->shader_gpu, p->shaders[i].shader);
			p->shaders[i].shader = NULL;
		}
	}
	for (i = 0; i < 2; i++) {
		if (p->shader_tex[i]) {
			SDL_DestroyTexture(p->shader_tex[i]);
			p->shader_tex[i] = NULL;
		}
	}
	p->shader_rtw = 0;
	p->shader_rth = 0;
	p->shader_on = 0;
}

#ifdef HAVE_SHADERC
static int shaders_compile_file(struct playpriv *p, struct shader_inst *sp)
{
	SDL_GPUShaderCreateInfo sci;
	SDL_GPURenderStateCreateInfo rsci;
	shaderc_compiler_t comp = NULL;
	shaderc_compile_options_t opts = NULL;
	shaderc_compilation_result_t res = NULL;
	size_t src_len;
	char *src;
	int ret = -1;

	if (!p->shader_gpu || !sp->path)
		return -1;

	src = (char *)SDL_LoadFile(sp->path, &src_len);
	if (!src) {
		if (p->verbose)
			printf("cannot read shader %s: %s\n", sp->path, SDL_GetError());
		return -1;
	}

	comp = shaderc_compiler_initialize();
	opts = shaderc_compile_options_initialize();
	if (!comp || !opts)
		goto out;

	shaderc_compile_options_set_target_env(opts, shaderc_target_env_vulkan,
					       shaderc_env_version_vulkan_1_0);
	res = shaderc_compile_into_spv(comp, src, src_len, shaderc_fragment_shader,
				       sp->path, "main", opts);
	if (shaderc_result_get_compilation_status(res) !=
	    shaderc_compilation_status_success) {
		printf("shader compile failed (%s):\n%s\n", sp->path,
		       shaderc_result_get_error_message(res));
		goto out;
	}

	SDL_zero(sci);
	sci.code = (const Uint8 *)shaderc_result_get_bytes(res);
	sci.code_size = shaderc_result_get_length(res);
	sci.entrypoint = "main";
	sci.format = SDL_GPU_SHADERFORMAT_SPIRV;
	sci.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
	sci.num_samplers = 1;
	sci.num_uniform_buffers = 1;

	sp->shader = SDL_CreateGPUShader(p->shader_gpu, &sci);
	if (!sp->shader) {
		printf("SDL_CreateGPUShader failed (%s): %s\n",
		       sp->path, SDL_GetError());
		goto out;
	}

	SDL_zero(rsci);
	rsci.fragment_shader = sp->shader;
	sp->state = SDL_CreateGPURenderState(p->ren, &rsci);
	if (!sp->state) {
		printf("SDL_CreateGPURenderState failed (%s): %s\n",
		       sp->path, SDL_GetError());
		SDL_ReleaseGPUShader(p->shader_gpu, sp->shader);
		sp->shader = NULL;
		goto out;
	}

	ret = 0;

out:
	if (res)
		shaderc_result_release(res);
	if (opts)
		shaderc_compile_options_release(opts);
	if (comp)
		shaderc_compiler_release(comp);
	SDL_free(src);
	return ret;
}

#else	/* HAVE_SHADERC */

static int shaders_compile_file(struct playpriv *p, struct shader_inst *sp)
{
	(void)p;
	(void)sp;
	if (p->verbose)
		printf("shader support disabled due to missing libshaderc\n");
	return -1;
}

#endif	/* HAVE_SHADERC */

static int shaders_load(struct playpriv *p)
{
	int i, loaded = 0;

	if (!p->ren || p->shader_cnt <= 0)
		return -1;

	p->shader_gpu = SDL_GetGPURendererDevice(p->ren);
	if (!p->shader_gpu) {
		if (p->verbose)
			printf("GPU renderer not active; shaders disabled\n");
		return -1;
	}

	for (i = 0; i < p->shader_cnt; i++) {
		if (p->shaders[i].state) {
			loaded++;
			continue;
		}
		if (shaders_compile_file(p, &p->shaders[i]) == 0)
			loaded++;
	}

	p->shader_on = (loaded > 0);
	return p->shader_on ? 0 : -1;
}

static void shaders_reload(struct playpriv *p)
{
	int i, ok = 0;

	if (!p->ren || p->shader_cnt <= 0)
		return;

	if (!p->shader_gpu) {
		p->shader_gpu = SDL_GetGPURendererDevice(p->ren);
		if (!p->shader_gpu)
			return;
	}

	for (i = 0; i < p->shader_cnt; i++) {
		struct shader_inst tmp;

		SDL_zero(tmp);
		tmp.path = p->shaders[i].path;

		if (shaders_compile_file(p, &tmp) == 0) {
			if (p->shaders[i].state)
				SDL_DestroyGPURenderState(p->shaders[i].state);
			if (p->shaders[i].shader)
				SDL_ReleaseGPUShader(p->shader_gpu, p->shaders[i].shader);
			p->shaders[i] = tmp;
			ok++;
		}
	}

	if (ok > 0)
		p->shader_on = 1;

	if (p->verbose)
		printf("\nreloaded %d/%d shaders\n", ok, p->shader_cnt);
}

#ifndef __EMSCRIPTEN__
static uint64_t SDLCALL frame_timer_cb(void *userdata, SDL_TimerID id, uint64_t interval)
{
	struct playpriv *p = (struct playpriv *)userdata;
	SDL_Event ev;

	(void)id;
	(void)interval;

	SDL_zero(ev);
	ev.type = p->ev_frame;
	ev.user.code = p->timer_gen;
	SDL_PushEvent(&ev);

	return 0;
}

static uint32_t SDLCALL drain_timer_cb(void *userdata, SDL_TimerID id, uint32_t interval)
{
	struct playpriv *p = (struct playpriv *)userdata;
	SDL_Event ev;

	(void)id;

	SDL_zero(ev);
	ev.type = p->ev_drain;
	SDL_PushEvent(&ev);

	return interval;
}

static void stop_frame_timer(struct playpriv *p)
{
	if (p->frame_timer) {
		SDL_RemoveTimer(p->frame_timer);
		p->frame_timer = 0;
	}
	p->timer_gen++;
}

static void stop_drain_timer(struct playpriv *p)
{
	if (p->drain_timer) {
		SDL_RemoveTimer(p->drain_timer);
		p->drain_timer = 0;
	}
}

static void start_drain_timer(struct playpriv *p)
{
	if (!p->drain_timer && p->ev_drain)
		p->drain_timer = SDL_AddTimer(10, drain_timer_cb, p);
}

static void schedule_next_frame(struct playpriv *p)
{
	int64_t delt_us;
	SDL_Event ev;

	stop_frame_timer(p);

	if (!p->running || p->paused || p->parserdone || !p->ev_frame)
		return;

	delt_us = (p->next_disp_us - now_us()) - (p->ren_us + p->dec_us);
	if (delt_us <= 0 || p->speedmode == 1) {
		SDL_zero(ev);
		ev.type = p->ev_frame;
		ev.user.code = p->timer_gen;
		SDL_PushEvent(&ev);
	} else {
		p->frame_timer = SDL_AddTimerNS(delt_us * 1000ULL, frame_timer_cb, p);
	}
}
#else
/* Emscripten single-threaded builds drive pacing from SDL_AppIterate (rAF). */
static void stop_frame_timer(struct playpriv *p)
{
	(void)p;
}

static void stop_drain_timer(struct playpriv *p)
{
	(void)p;
}

static void start_drain_timer(struct playpriv *p)
{
	(void)p;
}

static void schedule_next_frame(struct playpriv *p)
{
	(void)p;
}
#endif

static void queue_audio(struct playpriv *p, const void *adata, uint32_t size)
{
	if (p->err || !p->as || !adata || !size)
		return;

	SDL_PutAudioStreamData(p->as, adata, (int)size);
}

static void queue_video(struct playpriv *p, const struct sanframe *f)
{
	SDL_Palette *pal;
	SDL_PixelFormat fmt;
	uint16_t w, h;
	int i, linesz;

	if (p->err || !f->vid_data || !f->vid_size)
		return;

	if (p->have_newimg) {
		p->err = 1105;
		return;
	}

	w = (uint16_t)f->vid_xres;
	h = (uint16_t)f->vid_yres;

	if (w == 384 && h == 242 && p->animv1full == 0) {
		p->pxw = 320;
		p->pxh = 200;
	} else {
		p->pxw = w;
		p->pxh = h;
	}

	fmt = f->pal ? SDL_PIXELFORMAT_INDEX8 : SDL_PIXELFORMAT_RGB565;
	if (!p->surf || p->surf->w != p->pxw || p->surf->h != p->pxh ||
	    p->surf->format != fmt) {
		if (p->surf)
			SDL_DestroySurface(p->surf);
		p->surf = SDL_CreateSurface(p->pxw, p->pxh, fmt);
		if (!p->surf) {
			p->err = 1106;
			return;
		}
	}

	if ((uint32_t)p->surf->pitch == f->vid_pitch) {
		memcpy(p->surf->pixels, f->vid_data, p->pxh * f->vid_pitch);
	} else {
		linesz = p->pxw * (f->pal ? 1 : 2);
		for (i = 0; i < p->pxh; i++) {
			memcpy((uint8_t *)p->surf->pixels + (i * p->surf->pitch),
			       (const uint8_t *)f->vid_data + (i * f->vid_pitch),
			       linesz);
		}
	}

	if (f->pal) {
		pal = SDL_CreatePalette(256);
		if (pal) {
			memcpy(pal->colors, f->pal, 256 * sizeof(uint32_t));
			SDL_SetSurfacePalette(p->surf, pal);
			SDL_DestroyPalette(pal);
		} else {
			p->err = 1107;
			return;
		}
	}

	SDL_free(p->dbg_text);
	p->dbg_text = f->dbg_text ? SDL_strdup(f->dbg_text) : NULL;
	p->dbg_lines = 0;
	p->dbg_con = 0;
	if (p->dbg_text && p->dbg_text[0]) {
		const char *s = p->dbg_text;

		p->dbg_lines = 1;
		while ((s = strchr(s, '\n')) != NULL) {
			s++;
			if (*s)
				p->dbg_lines++;
		}
	}

	p->have_newimg = 1;
	p->vbufsize = f->vid_size;
	p->subid = f->txtres;
	p->err = 0;
	p->frame_dur_us = f->frame_duration_us;
}

static int decode_next(struct playpriv *p)
{
	struct sanframe f;
	int ret;

	SDL_zero(f);
	ret = sandec_decode_next_frame(p->sanctx, &f);
	if (ret != SANDEC_OK)
		return ret;

	p->currfrme = f.currfrme;
	p->maxfrme = f.maxfrme;
	p->animver = f.animver;
	if (f.aud_data && f.aud_size)
		queue_audio(p, f.aud_data, f.aud_size);
	if (f.vid_data && f.vid_size)
		queue_video(p, &f);

	return p->err ? p->err : SANDEC_OK;
}

/* render a 1-pixel-wide (1 pixel on SDL window that is) grid so I can count
 * source pixels better.
 */
static void render_grid(struct playpriv *p, uint16_t dispw, uint16_t disph)
{
	SDL_FRect dst;
	const SDL_Color *col;
	int dx, dy, dw, dh, x1, y1, pos;
	uint16_t x, y;

	if (!p->grid_on || !p->texw || !p->texh)
		return;

	if (!SDL_GetRenderLogicalPresentationRect(p->ren, &dst))
		return;

	dx = (int)dst.x;
	dy = (int)dst.y;
	dw = (int)dst.w;
	dh = (int)dst.h;

	/* only do it if the window actually is >4x the size of the source image,
	 * otherwise we'd only see the grid.
	 */
	if (dw < p->texw * 2 || dh < p->texh * 2)
		return;

	SDL_SetRenderLogicalPresentation(p->ren, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
	col = &grid_colors[p->grid_color];
	SDL_SetRenderDrawColor(p->ren, col->r, col->g, col->b, col->a);

	x1 = dx + dw - 1;
	y1 = dy + dh - 1;

	for (x = 0; x < p->texw; x++) {
		if (p->grid_corner == 0) {
			pos = dx + ((x + 1) * dw) / p->texw - 1;
		} else {
			pos = dx + (x * dw) / p->texw;
		}
		SDL_RenderLine(p->ren, pos, dy, pos, y1);
	}

	for (y = 0; y < p->texh; y++) {
		if (p->grid_corner == 0) {
			pos = dy + ((y + 1) * dh) / p->texh - 1;
		} else {
			pos = dy + (y * dh) / p->texh;
		}
		SDL_RenderLine(p->ren, dx, pos, x1, pos);
	}
	SDL_SetRenderLogicalPresentation(p->ren, dispw, disph, rmodes[p->renmode]);
}

static void render_debug_text(struct playpriv *p, uint16_t dispw, uint16_t disph)
{
	const SDL_Color *col;
	char *s, *nl;
	int outw, outh, vis, max_start, line = 0;
	float y = 0.0f;

	if (!p->dbg_on || !p->dbg_text || !p->dbg_text[0])
		return;

	if (!SDL_GetCurrentRenderOutputSize(p->ren, &outw, &outh))
		return;

	vis = outh / 8;
	if (vis < 1)
		return;

	max_start = p->dbg_lines > vis ? p->dbg_lines - vis : 0;
	if (p->dbg_line > max_start)
		p->dbg_line = max_start;
	if (p->dbg_line < 0)
		p->dbg_line = 0;

	SDL_SetRenderLogicalPresentation(p->ren, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
	col = &grid_colors[p->dbg_color];
	SDL_SetRenderDrawColor(p->ren, col->r, col->g, col->b, col->a);

	s = p->dbg_text;
	while (*s) {
		nl = strchr(s, '\n');
		if (nl)
			*nl = '\0';

		if (line >= p->dbg_line) {
			if (y + 8.0f > (float)outh) {
				if (nl)
					*nl = '\n';
				break;
			}
			if (*s)
				SDL_RenderDebugText(p->ren, 0.0f, y, s);
			y += 8.0f;
		}

		line++;
		if (!nl)
			break;

		*nl = '\n';
		s = nl + 1;
	}
	SDL_SetRenderLogicalPresentation(p->ren, dispw, disph, rmodes[p->renmode]);
}

static int format_status(struct playpriv *p, char *buf, int sz)
{
	int gx, len, extra;
	char tbuf[32], abuf[8];

	gx = p->grid_on ? (p->grid_color + 1) : 0;
	snprintf(abuf, sizeof(abuf), "%s%c", p->animver < 3 ? "ANIMv" : "SANM",
		 p->animver < 3 ? '0' + p->animver : ' ');
	snprintf(tbuf, sizeof(tbuf), "%4" PRIu64 "/%4" PRIu64 " us", p->dec_us, p->ren_us);
	len = snprintf(buf, sz,
		       "%s %4u/%4u  Dec/Ren%12s I%d S%c R%c P%d C%d G%d/%d =%d M%d",
		       abuf, p->currfrme, p->maxfrme, tbuf,
		       !!(p->sio.flags & SANDEC_FLAG_DO_FRAME_INTERPOLATION),
		       smodes_c[p->texsmooth], rmodes_c[p->renmode], p->autopause,
		       p->shader_on, gx, p->grid_corner,
		       p->last_ret, p->mortimermode);
	if (len < 0)
		return 0;

	if (!p->fullscreen && p->mouse_valid && len < sz) {
		/* X marks the pixel */
		extra = snprintf(buf + len, sz - len, " X(%03d,%03d)", p->mouse_x, p->mouse_y);
		if (extra > 0)
			len += extra;
	}

	if (len >= sz)
		len = sz - 1;

	return len;
}

static void render_status_text(struct playpriv *p, uint16_t dispw, uint16_t disph)
{
	const SDL_Color *col;
	char buf[160];
	int outw, outh, len;
	float x, y;

	if (!p->status_on)
		return;

	if (!SDL_GetCurrentRenderOutputSize(p->ren, &outw, &outh))
		return;

	len = format_status(p, buf, sizeof(buf));
	if (len <= 0)
		return;

	x = (float)(outw - len * 8);
	if (x < 0.0f)
		x = 0.0f;

	y = p->status_corner ? 0.0f : (float)(outh - 8);
	if (y < 0.0f)
		y = 0.0f;

	SDL_SetRenderLogicalPresentation(p->ren, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
	col = &grid_colors[p->status_color];
	SDL_SetRenderDrawColor(p->ren, col->r, col->g, col->b, col->a);
	SDL_RenderDebugText(p->ren, x, y, buf);
	SDL_SetRenderLogicalPresentation(p->ren, dispw, disph, rmodes[p->renmode]);
}

static int render_frame(struct playpriv *p, int flip)
{
	SDL_Texture *src_tex;
	int active_idx[MAX_SHADERS];
	int active_cnt = 0;
	int ret, nw, nh;
	uint16_t dispw, disph;

	if (p->err)
		return p->err;

	if (!flip && !p->tex)
		return 0;

	dispw = flip ? p->pxw : p->texw;
	disph = flip ? p->pxh : p->texh;

	if (dispw < 1 || disph < 1) {
		p->err = 1100;
		goto out;
	}

	if (!p->win) {
		p->win = SDL_CreateWindow("SAN/ANIM Player", dispw, disph,
					  SDL_WINDOW_RESIZABLE);
		if (!p->win) {
			p->err = 1101;
			goto out;
		}
		p->ren = SDL_CreateRenderer(p->win, p->shader_cnt > 0 ? "gpu" : NULL);
		if (!p->ren)
			p->ren = SDL_CreateRenderer(p->win, NULL);
		if (!p->ren) {
			SDL_DestroyWindow(p->win);
			p->win = NULL;
			p->err = 1101;
			goto out;
		}
		p->winw = dispw;
		p->winh = disph;
		if (p->nextmult == 0)
			p->nextmult = p->prevmult > 0 ? p->prevmult : 1;
		if (p->shader_cnt > 0)
			shaders_load(p);
	}

	if (flip && (p->texw != dispw || p->texh != disph)) {
		if (!p->fullscreen && p->nextmult == 0)
			p->nextmult = p->prevmult > 0 ? p->prevmult : 1;
	}

	if (p->nextmult < 0) {
		p->nextmult = 0;
		set_fullscreen(p, 1);
	}

	if (p->nextmult > 0) {
		p->prevmult = p->nextmult;
		nw = dispw * p->nextmult;
		nh = disph * p->nextmult;
		p->nextmult = 0;
		if (p->fullscreen) {
			SDL_SetWindowFullscreen(p->win, false);
#ifdef __EMSCRIPTEN__
			ems_exit_fullscreen();
			p->fullscreen = 0;
			SDL_ShowCursor();
			if (p->winw != nw || p->winh != nh) {
				SDL_SetWindowSize(p->win, nw, nh);
				p->winw = nw;
				p->winh = nh;
			}
			ems_sync_ui(p);
#else
			p->fullscreen = 0;
			/* SetWindowFullscreen() will trigger an event when done */
			return 0;
#endif
		} else if (p->winw != nw || p->winh != nh) {
			SDL_SetWindowSize(p->win, nw, nh);
			p->winw = nw;
			p->winh = nh;
		}
	}

	if (!p->ren) {
		p->err = 1102;
		goto out;
	}

	if (flip && p->have_newimg && p->surf) {
		if (!p->tex || p->texw != p->pxw || p->texh != p->pxh ||
		    p->texfmt != p->surf->format) {
			if (p->tex)
				SDL_DestroyTexture(p->tex);

			p->tex_conv = 0;
			p->tex = SDL_CreateTexture(p->ren, p->surf->format,
						   SDL_TEXTUREACCESS_STREAMING,
						   p->pxw, p->pxh);
			if (!p->tex) {
				p->tex = SDL_CreateTexture(p->ren,
							   SDL_PIXELFORMAT_ABGR8888,
							   SDL_TEXTUREACCESS_STREAMING,
							   p->pxw, p->pxh);
				p->tex_conv = 1;
			}
			if (!p->tex) {
				p->err = 1103;
				goto out;
			}
			p->texw = p->pxw;
			p->texh = p->pxh;
			p->texfmt = p->surf->format;
		}

		if (p->tex_conv) {
			SDL_Surface *conv;

			conv = SDL_ConvertSurface(p->surf, SDL_PIXELFORMAT_ABGR8888);
			if (!conv) {
				p->err = 1103;
				goto out;
			}
			SDL_UpdateTexture(p->tex, NULL, conv->pixels, conv->pitch);
			SDL_DestroySurface(conv);
		} else {
			SDL_UpdateTexture(p->tex, NULL, p->surf->pixels, p->surf->pitch);
			if (p->surf->format == SDL_PIXELFORMAT_INDEX8)
				SDL_SetTexturePalette(p->tex, SDL_GetSurfacePalette(p->surf));
		}

		p->have_newimg = 0;
	}

	if (!p->tex) {
		p->err = 1108;
		goto out;
	}

	src_tex = p->tex;

	if (p->shader_on) {
		int i;

		for (i = 0; i < p->shader_cnt; i++) {
			if (p->shaders[i].state)
				active_idx[active_cnt++] = i;
		}
	}

	if (active_cnt > 0) {
		int i, cur = 0;

		if (!p->shader_tex[0] || p->shader_rtw != p->texw || p->shader_rth != p->texh) {
			for (i = 0; i < 2; i++) {
				if (p->shader_tex[i])
					SDL_DestroyTexture(p->shader_tex[i]);
				p->shader_tex[i] = SDL_CreateTexture(p->ren,
								 SDL_PIXELFORMAT_ABGR8888,
								 SDL_TEXTUREACCESS_TARGET,
								 p->texw, p->texh);
			}
			if (p->shader_tex[0] && p->shader_tex[1]) {
				p->shader_rtw = p->texw;
				p->shader_rth = p->texh;
			}
		}

		if (p->shader_tex[0] && p->shader_tex[1]) {
			/* Resolve palette / format into shader_tex[0] */
			SDL_SetRenderTarget(p->ren, p->shader_tex[0]);
			SDL_SetRenderLogicalPresentation(p->ren, 0, 0,
							 SDL_LOGICAL_PRESENTATION_DISABLED);
			SDL_SetTextureScaleMode(p->tex, SDL_SCALEMODE_NEAREST);
			SDL_RenderTexture(p->ren, p->tex, NULL, NULL);

			/* Run intermediate passes (0 .. active_cnt - 2) at source res */
			for (i = 0; i < active_cnt - 1; i++) {
				struct shader_ubo ubo;
				int next = cur ^ 1;
				SDL_GPURenderState *st = p->shaders[active_idx[i]].state;

				ubo.tex_w = (float)p->texw;
				ubo.tex_h = (float)p->texh;
				ubo.out_w = (float)p->texw;
				ubo.out_h = (float)p->texh;

				SDL_SetRenderTarget(p->ren, p->shader_tex[next]);
				SDL_SetTextureScaleMode(p->shader_tex[cur], SDL_SCALEMODE_NEAREST);
				SDL_SetGPURenderStateFragmentUniforms(st, 0, &ubo, sizeof(ubo));
				SDL_SetGPURenderState(p->ren, st);
				SDL_RenderTexture(p->ren, p->shader_tex[cur], NULL, NULL);
				SDL_SetGPURenderState(p->ren, NULL);
				cur = next;
			}

			SDL_SetRenderTarget(p->ren, NULL);
			src_tex = p->shader_tex[cur];
		}
	}

	SDL_SetRenderDrawColor(p->ren, 0, 0, 0, SDL_ALPHA_OPAQUE);
	SDL_SetRenderLogicalPresentation(p->ren, dispw, disph, rmodes[p->renmode]);
	SDL_RenderClear(p->ren);
	SDL_SetTextureScaleMode(src_tex, smodes[p->texsmooth]);

	/* Run final pass directly to window/fullscreen */
	if (active_cnt > 0) {
		SDL_FRect dst;
		struct shader_ubo ubo;
		SDL_GPURenderState *st = p->shaders[active_idx[active_cnt - 1]].state;

		SDL_GetRenderLogicalPresentationRect(p->ren, &dst);
		ubo.tex_w = (float)p->texw;
		ubo.tex_h = (float)p->texh;
		ubo.out_w = dst.w;
		ubo.out_h = dst.h;
		SDL_SetGPURenderStateFragmentUniforms(st, 0, &ubo, sizeof(ubo));
		SDL_SetGPURenderState(p->ren, st);
	}

	ret = SDL_RenderTexture(p->ren, src_tex, NULL, NULL);
	if (active_cnt > 0)
		SDL_SetGPURenderState(p->ren, NULL);
	if (!ret) {
		p->err = 1104;
		goto out;
	}

	render_grid(p, dispw, disph);
	render_debug_text(p, dispw, disph);
	render_status_text(p, dispw, disph);
	SDL_RenderPresent(p->ren);

	if (flip) {
		if (p->autopause) {
			p->paused = 1;
			p->ptick_us = now_us();
#ifdef __EMSCRIPTEN__
			ems_sync_ui(p);
#endif
		}
		if (p->as && p->paused == 0)
			SDL_ResumeAudioStreamDevice(p->as);
	}

out:
	return p->err;
}

static int init_sdl(struct playpriv *p)
{
	SDL_AudioSpec spec;
	SDL_AudioStream *as;

	if (!SDL_Init(SDL_INIT_AUDIO | SDL_INIT_VIDEO | SDL_INIT_EVENTS))
		return 1000;

	p->ev_frame = SDL_RegisterEvents(2);
	if (p->ev_frame == 0)
		return 1001;
	p->ev_drain = p->ev_frame + 1;

	SDL_SetHint(SDL_HINT_APP_NAME, "SAN/ANIM Player");
	if (p->prevmult <= 0)
		p->prevmult = 1;

	spec.freq = SANDEC_AUDIO_SRATE;
	spec.format = SDL_AUDIO_S16LE;
	spec.channels = 2;
	as = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
				       &spec, NULL, NULL);
	p->as = as;
	if (as)
		SDL_PauseAudioStreamDevice(as);

	p->sdl_inited = 1;
	return 0;
}

static int sio_read(void *ctx, void *dst, uint32_t size)
{
	struct playpriv *p = (struct playpriv *)ctx;

	return FREAD(p->fhdl, dst, size) != (int64_t)size;
}

#ifdef __EMSCRIPTEN__
static void ems_cleanup_tmp(struct playpriv *p)
{
	if (p->ems_tmp_path) {
		unlink(p->ems_tmp_path);
		SDL_free(p->ems_tmp_path);
		p->ems_tmp_path = NULL;
	}
}

static void ems_clear_queue(struct playpriv *p)
{
	int i;

	for (i = p->ems_q_idx; i < p->ems_q_cnt; i++) {
		if (p->ems_q[i]) {
			unlink(p->ems_q[i]);
			SDL_free(p->ems_q[i]);
			p->ems_q[i] = NULL;
		}
	}
	p->ems_q_cnt = 0;
	p->ems_q_idx = 0;
}
#endif

static void finish_current_file(struct playpriv *p)
{
	stop_frame_timer(p);
	stop_drain_timer(p);

	if (p->fhdl) {
		FCLOSE(p->fhdl);
		p->fhdl = NULL;
	}
#ifdef __EMSCRIPTEN__
	ems_cleanup_tmp(p);
#endif

	p->running = 0;

	/* Let remaining audio finish playback: mainly for .SAD audio files */
	if (p->last_ret == SANDEC_DONE && p->as && p->speedmode < 2) {
		SDL_ResumeAudioStreamDevice(p->as);
		SDL_FlushAudioStream(p->as);
		if (SDL_GetAudioStreamQueued(p->as) != 0) {
			p->draining_audio = 1;
			start_drain_timer(p);
#ifdef __EMSCRIPTEN__
			ems_sync_ui(p);
#endif
			return;
		}
	}

	if (p->verbose || p->last_ret > SANDEC_OK)
		printf("\n%u/%u  %d\n", p->currfrme, p->maxfrme, p->last_ret);

#ifdef __EMSCRIPTEN__
	ems_sync_ui(p);
#endif
}

static void print_status(struct playpriv *p)
{
	char buf[160];

#ifndef __EMSCRIPTEN__
	if (!p->verbose || !p->running)
		return;

	format_status(p, buf, sizeof(buf));
	printf("\33[2K\r");
	if ((0 == p->dbg_con) && p->dbg_text && p->dbg_text[0]) {
		p->dbg_con = 1;
		printf("<<------------------------------------------------->>\n");
		printf("%s\n", p->dbg_text);
	}
	printf("%s", buf);
	fflush(stdout);
#else
	if (!p->running)
		return;

	format_status(p, buf, sizeof(buf));
	ems_js_set_status_line(buf);
#endif
}

static void step_frame(struct playpriv *p)
{
	uint64_t t1, t2;
	int ret;

	t1 = now_us();
	ret = decode_next(p);
	t2 = now_us();
	p->dec_us = t2 - t1;
	p->last_ret = ret;

	if (ret == SANDEC_DONE) {
		p->parserdone = 1;
		p->last_ret = 0;
		if (p->speedmode) {
			if (p->as)
				SDL_ClearAudioStream(p->as);
			finish_current_file(p);
			return;
		}
		if (p->as) {
			SDL_ResumeAudioStreamDevice(p->as);
			SDL_FlushAudioStream(p->as);
		}
		if (!p->as || SDL_GetAudioStreamQueued(p->as) == 0) {
			finish_current_file(p);
			return;
		}
		start_drain_timer(p);
		return;
	}

	if (ret != SANDEC_OK) {
		finish_current_file(p);
		return;
	}

	t1 = now_us();
	if (!p->have_newimg) {
		if (p->as && !p->paused)
			SDL_ResumeAudioStreamDevice(p->as);
		ret = 0;
	} else {
		ret = render_frame(p, 1);
	}
	t2 = now_us();

	if (ret != 0) {
		p->last_ret = ret;
		finish_current_file(p);
		return;
	}

	if (p->next_disp_us == 0) {
		p->ren_us = 0;
		p->next_disp_us = t2 + p->frame_dur_us;
	} else {
		p->ren_us = t2 - t1;
		p->next_disp_us += p->frame_dur_us;
	}
	p->frame_dur_us = 0;

	schedule_next_frame(p);
	print_status(p);
}

static void speedmode2(struct playpriv *p, const char *fn)
{
	struct sanframe f;
	uint64_t t0, t1, dt_ns, ms_int, ms_frac, fps_x10;
	uint32_t frames;
	char abuf[8];
	int ret;

	t0 = SDL_GetTicksNS();
	do {
		ret = sandec_decode_next_frame(p->sanctx, &f);
	} while (ret == SANDEC_OK);
	t1 = SDL_GetTicksNS();

	FCLOSE(p->fhdl);
	p->fhdl = NULL;
	p->last_ret = ret;

	if (p->verbose || ret > SANDEC_OK) {
		frames = f.currfrme;
		dt_ns = t1 - t0;
		ms_int = dt_ns / 1000000ULL;
		ms_frac = (dt_ns % 1000000ULL) / 10000ULL;
		fps_x10 = dt_ns ? ((uint64_t)frames * 10000000000ULL) / dt_ns : 0;
		snprintf(abuf, sizeof(abuf), "%s%c", f.animver < 3 ? "ANIMv" : "SANM",
			 f.animver < 3 ? '0' + f.animver : ' ');
		printf("%s: %s %u/%d frames in %llu.%02llu ms (%llu.%llu fps) ret=%d\n",
		       fn, abuf, frames, f.maxfrme, (unsigned long long)ms_int,
		       (unsigned long long)ms_frac,
		       (unsigned long long)(fps_x10 / 10ULL),
		       (unsigned long long)(fps_x10 % 10ULL),
		       ret);
	}
}

static int open_file(struct playpriv *p, char *fn, int is_ems_tmp)
{
	int ret;

	p->fhdl = FOPEN(fn, "rb");
	if (!p->fhdl) {
		if (p->verbose)
			printf("cannot open file %s\n", fn);
		goto err_cleanup;
	}

	p->autopause = 0;
	if (p->speedmode == 3) {
		p->speedmode = 0;
		p->autopause = 1;
	}

	if (!p->sdl_inited && p->speedmode < 2) {
		ret = init_sdl(p);
		if (ret) {
			FCLOSE(p->fhdl);
			p->fhdl = NULL;
			if (is_ems_tmp) {
#ifdef __EMSCRIPTEN__
				unlink(fn);
				SDL_free(fn);
#endif
			}
			return -1;
		}
	}

	ret = sandec_open(p->sanctx, &p->sio);
	if (ret) {
		if (p->verbose)
			printf("SAN invalid: %d\n", ret);
		FCLOSE(p->fhdl);
		p->fhdl = NULL;
		goto err_cleanup;
	}

	if (p->mortimermode) {
		ret = sandec_set_params(p->sanctx, 768, 576, 1);
		if (ret && p->verbose)
			printf("Mortimer params failed: %d\n", ret);
	}

	if (p->speedmode == 2) {
		speedmode2(p, fn);
		goto err_cleanup;
	}

#ifdef __EMSCRIPTEN__
	if (is_ems_tmp)
		p->ems_tmp_path = fn;
#else
	(void)is_ems_tmp;
#endif

	p->err = 0;
	p->have_newimg = 0;
	p->frame_dur_us = 0;
	p->running = 1;
	p->paused = 0;
	p->ptick_us = 0;
	p->parserdone = 0;
	p->ren_us = 0;
	p->dec_us = 0;
	p->next_disp_us = 0;

	step_frame(p);
#ifdef __EMSCRIPTEN__
	ems_sync_ui(p);
#endif
	return (p->running || p->draining_audio) ? 1 : 0;

err_cleanup:
#ifdef __EMSCRIPTEN__
	if (is_ems_tmp) {
		unlink(fn);
		SDL_free(fn);
	}
#endif
	return 0;
}

static int open_next_file(struct playpriv *p)
{
	int ret, i;
	char *fn, *c;

	while (p->arg_idx < p->argc) {
		c = p->argv[p->arg_idx++];
		i = (int)strlen(c);
		if (i < 2)
			continue;

		if (c[0] == '-') {
			if (strcmp(c, "-C") == 0) {
				if (p->arg_idx < p->argc && p->shader_cnt < MAX_SHADERS) {
					p->shaders[p->shader_cnt++].path = p->argv[p->arg_idx++];
					if (p->ren)
						shaders_load(p);
				}
				continue;
			}
			while (i--) {
				switch (c[1]) {
				case '0':
				case '1':
				case '2':
				case '3':
					p->speedmode = c[1] - '0';
					break;
				case 'f':
					p->nextmult = -1;
					break;
				case 'v':
					p->verbose++;
					break;
				case 's':
					p->sio.flags |= SANDEC_FLAG_NO_AUDIO;
					break;
				case 'm':
					p->mortimermode = 1;
					break;
				}
				c++;
			}
			continue;
		}

		fn = c;
		ret = open_file(p, fn, 0);
		if (ret != 0)
			return ret;
	}

#ifdef __EMSCRIPTEN__
	while (p->ems_q_idx < p->ems_q_cnt) {
		fn = p->ems_q[p->ems_q_idx];
		p->ems_q[p->ems_q_idx++] = NULL;
		ret = open_file(p, fn, 1);
		if (ret != 0)
			return ret;
	}
	if (p->ems_q_idx >= p->ems_q_cnt) {
		p->ems_q_idx = 0;
		p->ems_q_cnt = 0;
	}
#endif

	return 0;
}

#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE void sanplay_unlock_audio(void)
{
	if (ems_playpriv && ems_playpriv->as)
		SDL_ResumeAudioStreamDevice(ems_playpriv->as);
}

EMSCRIPTEN_KEEPALIVE void sanplay_on_fullscreen_change(int is_fs)
{
	struct playpriv *p = ems_playpriv;

	if (!p)
		return;

	is_fs = is_fs ? 1 : 0;
	if (!is_fs && p->win)
		SDL_SetWindowFullscreen(p->win, false);

	if (p->fullscreen == is_fs) {
		ems_sync_ui(p);
		return;
	}

	p->fullscreen = is_fs;
	if (is_fs) {
		p->mouse_valid = 0;
		SDL_HideCursor();
		if (p->tex)
			render_frame(p, 0);
	} else {
		SDL_ShowCursor();
		if (p->tex) {
			p->nextmult = p->prevmult > 0 ? p->prevmult : 1;
			render_frame(p, 0);
		} else if (p->win) {
			SDL_SetWindowSize(p->win, 640, 400);
			p->winw = 640;
			p->winh = 400;
			p->ems_idle_dirty = 1;
		}
	}

	ems_sync_ui(p);
}

EMSCRIPTEN_KEEPALIVE int sanplay_enqueue_file(const char *path, int replace)
{
	struct playpriv *p = ems_playpriv;
	char **nq;
	char *dup;
	int ncap;

	if (!p || !path || !path[0])
		return -1;

	if (replace) {
		if (p->as)
			SDL_ClearAudioStream(p->as);
		p->last_ret = SANDEC_OK;
		p->draining_audio = 0;
		if (p->running || p->fhdl)
			finish_current_file(p);
		ems_clear_queue(p);
	}

	if (p->ems_q_cnt >= p->ems_q_cap) {
		ncap = p->ems_q_cap ? p->ems_q_cap * 2 : 8;
		nq = (char **)SDL_realloc(p->ems_q, (size_t)ncap * sizeof(*nq));
		if (!nq)
			return -1;
		p->ems_q = nq;
		p->ems_q_cap = ncap;
	}

	dup = SDL_strdup(path);
	if (!dup)
		return -1;

	p->ems_q[p->ems_q_cnt++] = dup;
	if (p->as)
		SDL_ResumeAudioStreamDevice(p->as);

	return 0;
}

EMSCRIPTEN_KEEPALIVE void sanplay_set_scale(int mult)
{
	struct playpriv *p = ems_playpriv;
	int ret;

	if (!p || mult < 1 || mult > 8)
		return;

	p->prevmult = mult;
	p->nextmult = mult;
	if (p->tex) {
		ret = render_frame(p, 0);
		if (ret) {
			p->last_ret = ret;
			finish_current_file(p);
		}
	} else if (p->fullscreen || ems_is_fullscreen()) {
		set_fullscreen(p, 0);
	}
	ems_sync_ui(p);
}

EMSCRIPTEN_KEEPALIVE void sanplay_set_texsmooth(int mode)
{
	struct playpriv *p = ems_playpriv;
	int ret;

	if (!p || mode < 0 || mode >= SMODES_CNT)
		return;

	p->texsmooth = mode;
	if (p->tex) {
		ret = render_frame(p, 0);
		if (ret) {
			p->last_ret = ret;
			finish_current_file(p);
		}
	}
	ems_sync_ui(p);
}

EMSCRIPTEN_KEEPALIVE void sanplay_set_renmode(int mode)
{
	struct playpriv *p = ems_playpriv;
	int ret;

	if (!p || mode < 0 || mode >= RMODES_CNT)
		return;

	p->renmode = mode;
	if (p->tex) {
		ret = render_frame(p, 0);
		if (ret) {
			p->last_ret = ret;
			finish_current_file(p);
		}
	}
	ems_sync_ui(p);
}

EMSCRIPTEN_KEEPALIVE void sanplay_set_toggle(int id, int val)
{
	struct playpriv *p = ems_playpriv;
	int ret, redraw = 0;

	if (!p)
		return;

	val = val ? 1 : 0;

	switch (id) {
	case EMS_TOGGLE_PAUSE:
		if (!p->running || p->speedmode >= 1)
			break;
		if (val) {
			if (!p->paused) {
				p->paused = 1;
				p->autopause = 0;
				stop_frame_timer(p);
				if (p->as)
					SDL_PauseAudioStreamDevice(p->as);
				p->ptick_us = now_us();
			}
		} else {
			if (p->paused) {
				p->paused = 0;
				p->autopause = 0;
				p->next_disp_us += now_us() - p->ptick_us;
				if (p->as)
					SDL_ResumeAudioStreamDevice(p->as);
				schedule_next_frame(p);
			}
		}
		break;
	case EMS_TOGGLE_FULLSCREEN:
		set_fullscreen(p, val);
		return;
	case EMS_TOGGLE_INTERP:
		if (val)
			p->sio.flags |= SANDEC_FLAG_DO_FRAME_INTERPOLATION;
		else
			p->sio.flags &= ~SANDEC_FLAG_DO_FRAME_INTERPOLATION;
		if (p->status_on)
			redraw = 1;
		break;
	case EMS_TOGGLE_ANIMV1FULL:
		p->animv1full = val;
		break;
	case EMS_TOGGLE_STATUS:
		p->status_on = val;
		redraw = 1;
		break;
	case EMS_TOGGLE_STATUS_CORNER:
		p->status_corner = val;
		if (p->status_on)
			redraw = 1;
		break;
	case EMS_TOGGLE_GRID:
		p->grid_on = val;
		if (p->grid_on && p->dbg_on)
			p->dbg_color = (p->grid_color + 1) % 5;
		redraw = 1;
		break;
	case EMS_TOGGLE_GRID_CORNER:
		p->grid_corner = val;
		if (p->grid_on)
			redraw = 1;
		break;
	case EMS_TOGGLE_DBG:
		p->dbg_on = val;
		if (p->grid_on && p->dbg_on)
			p->dbg_color = (p->grid_color + 1) % 5;
		redraw = 1;
		break;
	default:
		return;
	}

	if (redraw && p->tex) {
		ret = render_frame(p, 0);
		if (ret) {
			p->last_ret = ret;
			finish_current_file(p);
		}
	}
	ems_sync_ui(p);
}

EMSCRIPTEN_KEEPALIVE void sanplay_action(int id)
{
	struct playpriv *p = ems_playpriv;

	if (!p)
		return;

	switch (id) {
	case EMS_ACT_STEP:
		if (!p->running)
			break;
		p->autopause = 1;
		if (p->paused) {
			p->paused = 0;
			p->next_disp_us += now_us() - p->ptick_us;
			if (p->as)
				SDL_ResumeAudioStreamDevice(p->as);
			schedule_next_frame(p);
		}
		break;
	case EMS_ACT_NEXT:
		if (!p->running)
			break;
		if (p->as)
			SDL_ClearAudioStream(p->as);
		finish_current_file(p);
		break;
	case EMS_ACT_STOP:
		if (p->as)
			SDL_ClearAudioStream(p->as);
		p->last_ret = SANDEC_OK;
		p->draining_audio = 0;
		finish_current_file(p);
		ems_clear_queue(p);
		if (p->tex) {
			SDL_DestroyTexture(p->tex);
			p->tex = NULL;
			p->texw = 0;
			p->texh = 0;
		}
		if (p->fullscreen || ems_is_fullscreen())
			set_fullscreen(p, 0);
		p->ems_idle_dirty = 1;
		break;
	default:
		return;
	}

	ems_sync_ui(p);
}

static void ems_poll_timers(struct playpriv *p)
{
	int64_t delt_us;

	if (p->draining_audio) {
		if (!p->as || SDL_GetAudioStreamQueued(p->as) == 0) {
			p->draining_audio = 0;
			if (p->verbose || p->last_ret > SANDEC_OK)
				printf("\n%u/%u  %d\n",
				       p->currfrme, p->maxfrme, p->last_ret);
		}
		return;
	}

	if (!p->running)
		return;

	if (p->parserdone) {
		if (p->speedmode) {
			if (p->as)
				SDL_ClearAudioStream(p->as);
			finish_current_file(p);
		} else if (!p->as || SDL_GetAudioStreamQueued(p->as) == 0) {
			finish_current_file(p);
		}
		return;
	}

	if (p->paused)
		return;

	if (p->speedmode == 1) {
		step_frame(p);
		return;
	}

	delt_us = (int64_t)(p->next_disp_us - now_us()) -
		  (int64_t)(p->ren_us + p->dec_us);
	if (delt_us <= 4000) {
		/* Avoid catch-up bursts after tab suspension */
		if (delt_us < -500000)
			p->next_disp_us = now_us();
		step_frame(p);
	}
}

static int ems_ensure_window(struct playpriv *p)
{
	if (!p->sdl_inited) {
		if (init_sdl(p) != 0)
			return -1;
	}

	if (!p->win) {
		p->win = SDL_CreateWindow("SAN/ANIM Player", 640, 400,
					  SDL_WINDOW_RESIZABLE);
		if (!p->win)
			return -1;
		p->ren = SDL_CreateRenderer(p->win, NULL);
		if (!p->ren) {
			SDL_DestroyWindow(p->win);
			p->win = NULL;
			return -1;
		}
		p->winw = 640;
		p->winh = 400;
	}

	return 0;
}

static void ems_render_idle(struct playpriv *p)
{
	if (!p->ren || p->tex)
		return;

	SDL_SetRenderLogicalPresentation(p->ren, 0, 0,
					 SDL_LOGICAL_PRESENTATION_DISABLED);
	SDL_SetRenderDrawColor(p->ren, 16, 16, 16, SDL_ALPHA_OPAQUE);
	SDL_RenderClear(p->ren);
	SDL_SetRenderDrawColor(p->ren, 224, 224, 224, SDL_ALPHA_OPAQUE);
	SDL_RenderDebugText(p->ren, 16.0f, 16.0f, "SAN/ANIM Player (WebAssembly)");
	SDL_RenderDebugText(p->ren, 16.0f, 36.0f,
			    "Drop .san/.anm/.znm/.sad files onto this page");
	SDL_RenderDebugText(p->ren, 16.0f, 52.0f,
			    "or select files with the button above.");
	SDL_RenderPresent(p->ren);
}

EM_JS(void, ems_setup_fullscreen_hook, (void), {
	if (typeof document === 'undefined' || window.__sanplay_fs_hook)
		return;
	window.__sanplay_fs_hook = true;

	function onFsChange() {
		var isFs = !!(document.fullscreenElement || document.webkitFullscreenElement);
		if (typeof Module !== 'undefined' && Module['ccall']) {
			Module['ccall']('sanplay_on_fullscreen_change', null,
					['number'], [isFs ? 1 : 0]);
		}
	}

	document.addEventListener('fullscreenchange', onFsChange);
	document.addEventListener('webkitfullscreenchange', onFsChange);
	document.addEventListener('fullscreenerror', onFsChange);
})

EM_JS(void, ems_setup_file_ui, (void), {
	if (typeof document === 'undefined' || window.__sanplay_ui_init)
		return;
	window.__sanplay_ui_init = true;
	var seq = 0;

	function handleFiles(fileList) {
		if (!fileList || !fileList.length)
			return;
		var files = Array.prototype.slice.call(fileList);
		var fs = Module['FS'];
		Module['ccall']('sanplay_unlock_audio', null, [], []);
		try { fs.mkdir('/tmp'); } catch (e) {}

		Promise.all(files.map(function(f) {
			return f.arrayBuffer().then(function(buf) {
				return { name: f.name, data: new Uint8Array(buf) };
			});
		})).then(function(items) {
			for (var i = 0; i < items.length; i++) {
				var safe = items[i].name.replace(/[^a-zA-Z0-9._-]/g, '_');
				var path = '/tmp/ems_' + (++seq) + '_' + safe;
				fs.writeFile(path, items[i].data);
				Module['ccall']('sanplay_enqueue_file', 'number',
						['string', 'number'],
						[path, i === 0 ? 1 : 0]);
			}
		});
	}

	var bar = document.createElement('div');
	bar.style.cssText = 'text-align:center;margin:8px 0;font-family:monospace;';
	var input = document.createElement('input');
	input.type = 'file';
	input.multiple = true;
	input.accept = '.san,.anm,.znm,.sad';
	input.addEventListener('change', function(e) {
		handleFiles(e.target.files);
		input.value = '';
		input.blur();
	});
	bar.appendChild(input);

	var canvas = Module['canvas'] || document.querySelector('canvas');
	if (canvas && canvas.parentNode)
		canvas.parentNode.insertBefore(bar, canvas);
	else
		document.body.insertBefore(bar, document.body.firstChild);

	window.addEventListener('dragover', function(e) {
		e.preventDefault();
	});
	window.addEventListener('drop', function(e) {
		e.preventDefault();
		if (e.dataTransfer && e.dataTransfer.files)
			handleFiles(e.dataTransfer.files);
	});
})
#endif	/* __EMSCRIPTEN__ */

SDL_AppResult SDL_AppInit(void **appstate, int argc, char *argv[])
{
	struct playpriv *p;
	int ret;

#ifndef __EMSCRIPTEN__
	if (argc < 2) {
		printf("usage: %s [-f] [-v] [-s] [-C shader.glsl]... [-[0..3]] <file.san/.anm> [file2.san] ...\n",
		       argv[0]);
		printf(" -f  start fullscreen\n -v be verbose\n -s no audio\n -C <file.glsl> add GPU fragment shader pass (repeatable, max %d)\n -0..3 speedmode\n",
		       MAX_SHADERS);
		return SDL_APP_FAILURE;
	}

	SDL_SetHint(SDL_HINT_MAIN_CALLBACK_RATE, "waitevent");
#endif

	p = (struct playpriv *)SDL_calloc(1, sizeof(*p));
	if (!p)
		return SDL_APP_FAILURE;

	ret = sandec_init(&p->sanctx);
	if (ret) {
		printf("SAN init failed: %d\n", ret);
		SDL_free(p);
		return SDL_APP_FAILURE;
	}

	p->argc = argc;
	p->argv = argv;
	p->arg_idx = 1;
	p->prevmult = 1;
	p->dbg_color = 4;
	p->status_color = 4;

	p->sio.ioread = sio_read;
	p->sio.userctx = p;
	p->sio.flags = 0;

	*appstate = p;

#ifdef __EMSCRIPTEN__
	p->verbose = 1;
	p->ems_ui_sig = ~0U;
	ems_playpriv = p;
	ems_setup_fullscreen_hook();
	ems_setup_file_ui();
#endif

	/* Open the first file now so waitevent has an initial event (or exits in -2 mode) */
	ret = open_next_file(p);
	if (ret < 0)
		return SDL_APP_FAILURE;
	if (ret == 0) {
#ifdef __EMSCRIPTEN__
		if (ems_ensure_window(p) != 0)
			return SDL_APP_FAILURE;
		p->ems_idle_dirty = 1;
		ems_sync_ui(p);
		return SDL_APP_CONTINUE;
#else
		return SDL_APP_SUCCESS;
#endif
	}

#ifdef __EMSCRIPTEN__
	ems_sync_ui(p);
#endif
	return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
	struct playpriv *p = (struct playpriv *)appstate;
	SDL_KeyboardEvent *ke;
	int ret;

	if (event->type == SDL_EVENT_QUIT)
		return SDL_APP_SUCCESS;

	if (p->ev_drain && event->type == p->ev_drain) {
		if (p->draining_audio) {
			if (!p->as || SDL_GetAudioStreamQueued(p->as) == 0) {
				stop_drain_timer(p);
				p->draining_audio = 0;
				if (p->verbose || p->last_ret > SANDEC_OK)
					printf("\n%u/%u  %d\n",
					       p->currfrme, p->maxfrme, p->last_ret);
			}
		} else if (p->running && p->parserdone) {
			if (p->speedmode) {
				if (p->as)
					SDL_ClearAudioStream(p->as);
				finish_current_file(p);
			} else if (!p->as || SDL_GetAudioStreamQueued(p->as) == 0) {
				finish_current_file(p);
			}
		} else {
			stop_drain_timer(p);
		}
		return SDL_APP_CONTINUE;
	}

	if (event->type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN ||
	    event->type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) {
		int is_fs = (event->type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN);

		p->fullscreen = is_fs;
		if (is_fs) {
			p->mouse_valid = 0;
			SDL_HideCursor();
		} else {
			p->nextmult = p->prevmult > 0 ? p->prevmult : 1;
			SDL_ShowCursor();
		}
		if (p->tex) {
			ret = render_frame(p, 0);
			if (ret) {
				p->last_ret = ret;
				finish_current_file(p);
				return SDL_APP_CONTINUE;
			}
		}
#ifdef __EMSCRIPTEN__
		else if (!p->running) {
			p->ems_idle_dirty = 1;
		}
		ems_sync_ui(p);
#endif
		print_status(p);
		return SDL_APP_CONTINUE;
	}

#ifdef __EMSCRIPTEN__
	if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
		if (p->as && p->running && !p->paused)
			SDL_ResumeAudioStreamDevice(p->as);
	}
	if (!p->running && event->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
		if (p->tex)
			render_frame(p, 0);
		else
			p->ems_idle_dirty = 1;
		return SDL_APP_CONTINUE;
	}
#endif

	if (!p->running) {
		if (event->type == SDL_EVENT_KEY_DOWN) {
			ke = (SDL_KeyboardEvent *)event;
			if (ke->down && ke->repeat == 0 &&
			    ke->scancode == SDL_SCANCODE_F && p->win) {
#ifdef __EMSCRIPTEN__
				set_fullscreen(p, !ems_is_fullscreen());
#else
				set_fullscreen(p, !p->fullscreen);
#endif
			}
		}
		return SDL_APP_CONTINUE;
	}

	if (p->ev_frame && event->type == p->ev_frame) {
		if (event->user.code != p->timer_gen || p->paused || p->parserdone)
			return SDL_APP_CONTINUE;

		p->frame_timer = 0;
		step_frame(p);
		return SDL_APP_CONTINUE;
	}

	if (event->type == SDL_EVENT_WINDOW_MOUSE_LEAVE) {
		if (p->mouse_valid) {
			p->mouse_valid = 0;
			print_status(p);
			if (p->status_on) {
				ret = render_frame(p, 0);
				if (ret) {
					p->last_ret = ret;
					finish_current_file(p);
				}
			}
		}
	} else if (event->type == SDL_EVENT_MOUSE_MOTION) {
		if (!p->fullscreen && p->ren && p->texw && p->texh) {
			float lx, ly;
			int nx = 0, ny = 0, valid = 0;

			if (SDL_RenderCoordinatesFromWindow(p->ren,
							    event->motion.x,
							    event->motion.y,
							    &lx, &ly)) {
				if (lx >= 0.0f && ly >= 0.0f) {
					nx = (int)lx;
					ny = (int)ly;
					if (nx < p->texw && ny < p->texh)
						valid = 1;
				}
			}

			if (valid != p->mouse_valid ||
			    (valid && (nx != p->mouse_x || ny != p->mouse_y))) {
				p->mouse_valid = valid;
				p->mouse_x = nx;
				p->mouse_y = ny;
				print_status(p);
				if (p->status_on) {
					ret = render_frame(p, 0);
					if (ret) {
						p->last_ret = ret;
						finish_current_file(p);
					}
				}
			}
		}
	} else if (event->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
		ret = render_frame(p, 0);
		if (ret) {
			p->last_ret = ret;
			finish_current_file(p);
		}
	} else if (event->type == SDL_EVENT_KEY_DOWN) {
		ke = (SDL_KeyboardEvent *)event;
		if (!ke->down)
			return SDL_APP_CONTINUE;
		if (ke->repeat != 0 &&
		    ke->scancode != SDL_SCANCODE_UP &&
		    ke->scancode != SDL_SCANCODE_DOWN)
			return SDL_APP_CONTINUE;

		if (ke->scancode == SDL_SCANCODE_SPACE && p->speedmode < 1) {
			if (p->paused && p->autopause) {
				p->paused = 0;
				p->autopause = 0;
			} else {
				p->paused ^= 1;
			}

			if (!p->paused) {
				p->next_disp_us += now_us() - p->ptick_us;
				if (p->as)
					SDL_ResumeAudioStreamDevice(p->as);
				schedule_next_frame(p);
			} else {
				stop_frame_timer(p);
				if (p->as)
					SDL_PauseAudioStreamDevice(p->as);
				p->ptick_us = now_us();
			}
		} else if (ke->scancode == SDL_SCANCODE_N) {
			if (p->as)
				SDL_ClearAudioStream(p->as);
			finish_current_file(p);
		} else if (ke->scancode == SDL_SCANCODE_PERIOD) {
			p->autopause = 1;
			if (p->paused) {
				p->paused = 0;
				p->next_disp_us += now_us() - p->ptick_us;
				if (p->as)
					SDL_ResumeAudioStreamDevice(p->as);
				schedule_next_frame(p);
			}
		} else if (ke->scancode == SDL_SCANCODE_Q) {
			if (p->as)
				SDL_ClearAudioStream(p->as);
#ifdef __EMSCRIPTEN__
			sanplay_action(EMS_ACT_STOP);
			return SDL_APP_CONTINUE;
#else
			return SDL_APP_SUCCESS;
#endif
		} else if (ke->scancode == SDL_SCANCODE_F) {
			/*
			 * Queue fullscreen state change with SDL. Per SDL docs,
			 * this may be denied by the windowing system, otherwise
			 * a window state change event will be triggered.
			 */
#ifdef __EMSCRIPTEN__
			set_fullscreen(p, !ems_is_fullscreen());
#else
			set_fullscreen(p, !p->fullscreen);
#endif
		} else if (ke->scancode >= SDL_SCANCODE_1 &&
			   ke->scancode <= SDL_SCANCODE_8) {
			p->nextmult = ke->scancode - SDL_SCANCODE_1 + 1;
			ret = render_frame(p, 0);
			if (ret) {
				p->last_ret = ret;
				finish_current_file(p);
			}
		} else if (ke->scancode == SDL_SCANCODE_I) {
			p->sio.flags ^= SANDEC_FLAG_DO_FRAME_INTERPOLATION;
			if (p->status_on)
				render_frame(p, 0);
		} else if (ke->scancode == SDL_SCANCODE_L) {
			p->animv1full ^= 1;
		} else if (ke->scancode == SDL_SCANCODE_S) {
			if (++p->texsmooth >= SMODES_CNT)
				p->texsmooth = 0;
			ret = render_frame(p, 0);
			if (ret) {
				p->last_ret = ret;
				finish_current_file(p);
			}
		} else if (ke->scancode == SDL_SCANCODE_C) {
			if (p->shader_cnt > 0) {
				if (ke->mod & SDL_KMOD_SHIFT)
					shaders_reload(p);
				else
					p->shader_on ^= 1;

				ret = render_frame(p, 0);
				if (ret) {
					p->last_ret = ret;
					finish_current_file(p);
				}
			}
		} else if (ke->scancode == SDL_SCANCODE_G) {
			if (ke->mod & SDL_KMOD_SHIFT) {
				p->grid_color = (p->grid_color + 1) % 5;
			} else {
				p->grid_on ^= 1;
				if (p->grid_on && p->dbg_on)
					p->dbg_color = (p->grid_color + 1) % 5;
			}
			ret = render_frame(p, 0);
			if (ret) {
				p->last_ret = ret;
				finish_current_file(p);
			}
		} else if (ke->scancode == SDL_SCANCODE_H) {
			p->grid_corner ^= 1;
			if (p->grid_on) {
				ret = render_frame(p, 0);
				if (ret) {
					p->last_ret = ret;
					finish_current_file(p);
				}
			}
		} else if (ke->scancode == SDL_SCANCODE_D) {
			if (ke->mod & SDL_KMOD_SHIFT) {
				p->dbg_color = (p->dbg_color + 1) % 5;
			} else {
				p->dbg_on ^= 1;
				if (p->grid_on && p->dbg_on)
					p->dbg_color = (p->grid_color + 1) % 5;
			}
			ret = render_frame(p, 0);
			if (ret) {
				p->last_ret = ret;
				finish_current_file(p);
			}
		} else if (ke->scancode == SDL_SCANCODE_UP) {
			if (p->dbg_on && p->dbg_line > 0) {
				p->dbg_line--;
				ret = render_frame(p, 0);
				if (ret) {
					p->last_ret = ret;
					finish_current_file(p);
				}
			}
		} else if (ke->scancode == SDL_SCANCODE_DOWN) {
			if (p->dbg_on) {
				p->dbg_line++;
				ret = render_frame(p, 0);
				if (ret) {
					p->last_ret = ret;
					finish_current_file(p);
				}
			}
		} else if (ke->scancode == SDL_SCANCODE_U) {
			if (ke->mod & SDL_KMOD_SHIFT)
				p->status_color = (p->status_color + 1) % 5;
			else
				p->status_on ^= 1;
			ret = render_frame(p, 0);
			if (ret) {
				p->last_ret = ret;
				finish_current_file(p);
			}
		} else if (ke->key == SDLK_Z) {	/* SDLK wegen meinem deutschen keyboard */
			p->status_corner ^= 1;
			if (p->status_on) {
				ret = render_frame(p, 0);
				if (ret) {
					p->last_ret = ret;
					finish_current_file(p);
				}
			}
		} else if (ke->scancode == SDL_SCANCODE_R) {
			if (ke->mod & SDL_KMOD_SHIFT) {
				if (--p->renmode < 0)
					p->renmode = RMODES_CNT - 1;
			} else {
				if (++p->renmode >= RMODES_CNT)
					p->renmode = 0;
			}
			ret = render_frame(p, 0);
			if (ret) {
				p->last_ret = ret;
				finish_current_file(p);
			}
		}
#ifdef __EMSCRIPTEN__
		ems_sync_ui(p);
#endif
		print_status(p);
	}

	return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
	struct playpriv *p = (struct playpriv *)appstate;
	int ret;

#ifdef __EMSCRIPTEN__
	ems_poll_timers(p);
#endif

	if (!p->running && !p->draining_audio) {
		ret = open_next_file(p);
		if (ret < 0)
			return SDL_APP_FAILURE;
		if (ret == 0) {
#ifdef __EMSCRIPTEN__
			if (p->fullscreen || ems_is_fullscreen())
				set_fullscreen(p, 0);
			if (p->ems_idle_dirty) {
				ems_render_idle(p);
				p->ems_idle_dirty = 0;
			}
			ems_sync_ui(p);
			return SDL_APP_CONTINUE;
#else
			return SDL_APP_SUCCESS;
#endif
		}
	}

	return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
	struct playpriv *p = (struct playpriv *)appstate;

	(void)result;

	if (!p)
		return;

	stop_frame_timer(p);
	stop_drain_timer(p);

	if (p->fhdl)
		FCLOSE(p->fhdl);
#ifdef __EMSCRIPTEN__
	ems_cleanup_tmp(p);
	ems_clear_queue(p);
	SDL_free(p->ems_q);
	ems_playpriv = NULL;
#endif
	if (p->sanctx)
		sandec_exit(&p->sanctx);
	if (p->surf)
		SDL_DestroySurface(p->surf);
	if (p->tex)
		SDL_DestroyTexture(p->tex);
	if (p->as)
		SDL_DestroyAudioStream(p->as);
	free_shaders(p);
	if (p->ren)
		SDL_DestroyRenderer(p->ren);
	if (p->win)
		SDL_DestroyWindow(p->win);
	if (p->verbose)
		putchar('\n');

	SDL_free(p->dbg_text);
	SDL_free(p);
}
