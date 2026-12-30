#include "dc-capture.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static inline void init_textures(struct dc_capture *capture)
{
	if (capture->compatibility) {
		capture->texture = gs_texture_create(capture->width, capture->height, GS_BGRA, 1, NULL, GS_DYNAMIC);
	} else {
		capture->texture = gs_texture_create_gdi(capture->width, capture->height);
	}

	if (!capture->texture) {
		blog(LOG_WARNING, "[dc_capture_init] Failed to "
				  "create textures");
		return;
	}

	capture->valid = true;
}

void dc_capture_init(struct dc_capture *capture, int x, int y, uint32_t width, uint32_t height, bool cursor,
		     bool compatibility)
{
	memset(capture, 0, sizeof(struct dc_capture));

	capture->x = x;
	capture->y = y;
	capture->width = width;
	capture->height = height;
	capture->capture_cursor = cursor;

	obs_enter_graphics();

	if (!gs_gdi_texture_available())
		compatibility = true;

	capture->compatibility = compatibility;

	init_textures(capture);

	obs_leave_graphics();

	if (!capture->valid)
		return;

	if (compatibility) {
		BITMAPINFO bi = {0};
		BITMAPINFOHEADER *bih = &bi.bmiHeader;
		bih->biSize = sizeof(BITMAPINFOHEADER);
		bih->biBitCount = 32;
		bih->biWidth = width;
		bih->biHeight = height;
		bih->biPlanes = 1;

		const HDC hdc = CreateCompatibleDC(NULL);
		if (hdc) {
			const HBITMAP bmp =
				CreateDIBSection(capture->hdc, &bi, DIB_RGB_COLORS, (void **)&capture->bits, NULL, 0);
			if (bmp) {
				capture->hdc = hdc;
				capture->bmp = bmp;
				capture->old_bmp = SelectObject(capture->hdc, capture->bmp);
			} else {
				DeleteDC(hdc);
			}
		}
	}
}

void dc_capture_free(struct dc_capture *capture)
{
	if (capture->cached_icon) {
		DestroyIcon(capture->cached_icon);
		capture->cached_icon = NULL;
	}

	if (capture->hdc) {
		SelectObject(capture->hdc, capture->old_bmp);
		DeleteDC(capture->hdc);
		DeleteObject(capture->bmp);
	}

	obs_enter_graphics();
	gs_texture_destroy(capture->extra_texture);
	gs_texture_destroy(capture->texture);
	obs_leave_graphics();

	memset(capture, 0, sizeof(struct dc_capture));
}

static void draw_cursor(struct dc_capture *capture, HDC hdc, HWND window)
{
	CURSORINFO *ci = &capture->ci;
	POINT win_pos = {capture->x, capture->y};

	if (!(capture->ci.flags & CURSOR_SHOWING))
		return;

	/* Cache copied HICON and hotspot across frames while HCURSOR is unchanged
	 * (avoids CopyIcon + GetIconInfo + 2x GDI bitmap alloc/free every frame). */
	if (ci->hCursor != capture->last_cursor || !capture->cached_icon) {
		if (capture->cached_icon) {
			DestroyIcon(capture->cached_icon);
			capture->cached_icon = NULL;
		}
		capture->last_cursor = ci->hCursor;

		HICON icon = CopyIcon(ci->hCursor);
		if (!icon)
			return;

		ICONINFO ii;
		if (GetIconInfo(icon, &ii)) {
			capture->cursor_xhotspot = (int)ii.xHotspot;
			capture->cursor_yhotspot = (int)ii.yHotspot;
			if (ii.hbmColor)
				DeleteObject(ii.hbmColor);
			if (ii.hbmMask)
				DeleteObject(ii.hbmMask);
			capture->cached_icon = icon;
		} else {
			DestroyIcon(icon);
			return;
		}
	}

	POINT pos;
	if (window)
		ClientToScreen(window, &win_pos);

	pos.x = ci->ptScreenPos.x - capture->cursor_xhotspot - win_pos.x;
	pos.y = ci->ptScreenPos.y - capture->cursor_yhotspot - win_pos.y;

	DrawIconEx(hdc, pos.x, pos.y, capture->cached_icon, 0, 0, 0, NULL, DI_NORMAL);
}

static inline HDC dc_capture_get_dc(struct dc_capture *capture)
{
	if (!capture->valid)
		return NULL;

	if (capture->compatibility)
		return capture->hdc;
	else
		return gs_texture_get_dc(capture->texture);
}

static inline void dc_capture_release_dc(struct dc_capture *capture)
{
	if (capture->compatibility) {
		gs_texture_set_image(capture->texture, capture->bits, capture->width * 4, false);
	} else {
		gs_texture_release_dc(capture->texture);
	}
}

void dc_capture_capture(struct dc_capture *capture, HWND window)
{
	HDC hdc_target;
	HDC hdc;

	if (capture->capture_cursor) {
		memset(&capture->ci, 0, sizeof(CURSORINFO));
		capture->ci.cbSize = sizeof(CURSORINFO);
		capture->cursor_captured = GetCursorInfo(&capture->ci);
	}

	hdc = dc_capture_get_dc(capture);
	if (!hdc) {
		blog(LOG_WARNING, "[capture_screen] Failed to get "
				  "texture DC");
		return;
	}

	hdc_target = GetDC(window);

	BitBlt(hdc, 0, 0, capture->width, capture->height, hdc_target, capture->x, capture->y, SRCCOPY);

	ReleaseDC(window, hdc_target);

	if (capture->cursor_captured && !capture->cursor_hidden)
		draw_cursor(capture, hdc, window);

	dc_capture_release_dc(capture);

	capture->texture_written = true;
}

void dc_capture_render(struct dc_capture *capture, bool texcoords_centered)
{
	if (capture->valid && capture->texture_written) {
		gs_texture_t *texture = capture->texture;
		const bool compatibility = capture->compatibility;
		bool linear_sample = compatibility;
		if (!linear_sample && !texcoords_centered) {
			if (!capture->extra_texture) {
				capture->extra_texture =
					gs_texture_create(capture->width, capture->height, GS_BGRA, 1, NULL, 0);
			}
			if (capture->extra_texture) {
				gs_copy_texture(capture->extra_texture, texture);
				texture = capture->extra_texture;
				linear_sample = true;
			}
		}

		const char *tech_name = "Draw";
		float multiplier = 1.f;
		switch (gs_get_color_space()) {
		case GS_CS_SRGB_16F:
		case GS_CS_709_EXTENDED:
			if (!linear_sample)
				tech_name = "DrawSrgbDecompress";
			break;
		case GS_CS_709_SCRGB:
			if (linear_sample)
				tech_name = "DrawMultiply";
			else
				tech_name = "DrawSrgbDecompressMultiply";
			multiplier = obs_get_video_sdr_white_level() / 80.f;
		}

		gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_OPAQUE);
		gs_technique_t *tech = gs_effect_get_technique(effect, tech_name);
		gs_eparam_t *image = gs_effect_get_param_by_name(effect, "image");

		const bool previous = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(linear_sample);
		gs_enable_blending(false);

		if (linear_sample)
			gs_effect_set_texture_srgb(image, texture);
		else
			gs_effect_set_texture(image, texture);

		gs_eparam_t *multiplier_param = gs_effect_get_param_by_name(effect, "multiplier");
		gs_effect_set_float(multiplier_param, multiplier);

		const uint32_t flip = compatibility ? GS_FLIP_V : 0;
		const size_t passes = gs_technique_begin(tech);
		for (size_t i = 0; i < passes; i++) {
			if (gs_technique_begin_pass(tech, i)) {
				gs_draw_sprite(texture, flip, 0, 0);

				gs_technique_end_pass(tech);
			}
		}
		gs_technique_end(tech);

		gs_enable_blending(true);
		gs_enable_framebuffer_srgb(previous);
	}
}
