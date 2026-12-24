#include "camera.h"
#include "log.h"
#include "upscaler.h"
#include "settings.h"
#include "scene_finder.h"

#include <math.h>

// Constant buffers are divided into registers of four numbers each.
typedef float Register[4];

// Primal shadersobj.dat, CViewportShaderParameterProvider (RDEF, 912 bytes).
// The geometry shaders use cb0[20..23] and cb0[24..27] as rows. Pixel shaders
// subtract cb0[53].xy from SV_Position before writing the velocity to o4.xy.
namespace view_buffer
{
    enum : UINT
    {
        SIZE = 912,
        INVERSE_PROJECTION = 0, PROJECTION = 8, VIEW_PROJECTION = 16,
        LOCAL_VIEW_PROJECTION = 20, PREVIOUS_LOCAL_VIEW_PROJECTION = 24,
        RENDER_SIZE = 40, POSITION = 42, PREVIOUS_POSITION = 43, MOTION_OFFSETS = 53,
    };
}

// Distances on the screen can be measured in pixels or, as the graphics card does it, from
// -1 (left or bottom) to +1 (right or top). "Shift" below always means the second kind.
struct Shift { float x = 0, y = 0; };

static Size render_size, output_size;
static Jitter jitter;
static unsigned frame_number;

static int view_buffers_seen, view_buffers_shifted;  // in this frame
static bool game_shift_known;        // in this frame
static Shift game_shift;             // the game's SMAA may move the camera as well
static Shift previous_game_shift;

// The cameras of this frame. The world and the weapon in the player's hands use different
// lenses, so there is more than one.
struct SeenCamera
{
    float lens;
    int times_used;
    CameraView view;
};
static const int MAX_CAMERAS = 6;
static SeenCamera seen_cameras[MAX_CAMERAS];
static int seen_camera_count;
static CameraView completed;
static bool have_completed;


static bool nearly_equal(float a, float b) { return fabsf(a - b) <= 1e-3f * fabsf(b); }

void camera_set_sizes(Size new_render_size, Size new_output_size)
{
    render_size = new_render_size;
    output_size = new_output_size;
}

Jitter camera_jitter() { return jitter; }
bool camera_was_shifted() { return view_buffers_shifted > 0; }

void camera_forget_frame()
{
    seen_camera_count = 0;
    view_buffers_seen = 0;
    view_buffers_shifted = 0;
}

// The Halton sequence: numbers between 0 and 1 that look random but fill the range evenly.
static float halton(int index, int base)
{
    float result = 0, fraction = 1;
    for (; index > 0; index /= base)
    {
        fraction /= base;
        result += fraction * (index % base);
    }
    return result;
}

static void choose_next_jitter()
{
    if (!settings.method) { jitter = {}; return; }
    ++frame_number;

    // NVIDIA's advice: 8 different positions for every pixel of the output.
    int positions = 16;
    if (render_size.width && output_size.width > render_size.width)
    {
        const float scale = (float)output_size.width / render_size.width;
        positions = (int)ceilf(8 * scale * scale);
    }
    const int index = frame_number % positions + 1;
    jitter.x = halton(index, 2) - 0.5f;
    jitter.y = halton(index, 3) - 0.5f;
}

void camera_next_frame()
{
    have_completed = camera_peek_main_view(completed);
    static unsigned frames;
    if (++frames == 120 || frames == 1200)
        log_line("Primal camera: %d viewport uploads, %d shifted, %d accepted lenses, expected %ux%u",
                 view_buffers_seen, view_buffers_shifted, seen_camera_count, render_size.width, render_size.height);
    seen_camera_count = 0;
    view_buffers_seen = view_buffers_shifted = 0;
    game_shift_known = false;
    choose_next_jitter();
}

// ---- Remembering the camera for frame generation ----

static void remember_camera(const Register* registers)
{
    using namespace view_buffer;
    const float lens = registers[PROJECTION][0];

    for (int i = 0; i < seen_camera_count; ++i)
        if (seen_cameras[i].lens == lens) { ++seen_cameras[i].times_used; return; }
    if (seen_camera_count == MAX_CAMERAS) return;

    SeenCamera& camera = seen_cameras[seen_camera_count++];
    camera.lens = lens;
    camera.times_used = 1;
    CameraView& view = camera.view;

    for (int row = 0; row < 4; ++row)
        for (int i = 0; i < 4; ++i)
        {
            view.projection.at[row][i] = registers[PROJECTION + row][i];
            view.view_projection.at[row][i] = registers[LOCAL_VIEW_PROJECTION + row][i];
            view.previous_view_projection.at[row][i] = registers[PREVIOUS_LOCAL_VIEW_PROJECTION + row][i];
        }

    // Take the game's own shift out again. Row 0 is x, row 1 is y, row 3 is w.
    const float now[2] = { game_shift.x, game_shift.y };
    const float before[2] = { previous_game_shift.x, previous_game_shift.y };
    for (int row = 0; row < 2; ++row)
        for (int i = 0; i < 4; ++i)
        {
            view.projection.at[row][i] -= now[row] * registers[PROJECTION + 3][i];
            view.view_projection.at[row][i] -= now[row] * registers[LOCAL_VIEW_PROJECTION + 3][i];
            view.previous_view_projection.at[row][i] -= before[row] * registers[PREVIOUS_LOCAL_VIEW_PROJECTION + 3][i];
        }

    for (int i = 0; i < 3; ++i)
    {
        view.position[i] = registers[POSITION][i];
        view.previous_position[i] = registers[PREVIOUS_POSITION][i];
    }
}

bool camera_peek_main_view(CameraView& view)
{
    // The world is drawn in several steps and the weapon in one, so the camera used most
    // often is the world's. If two are equal, take the one that sees more.
    const SeenCamera* main = nullptr;
    for (int i = 0; i < seen_camera_count; ++i)
    {
        const SeenCamera& camera = seen_cameras[i];
        if (!main || camera.times_used > main->times_used ||
            (camera.times_used == main->times_used && camera.lens < main->lens))
            main = &camera;
    }
    if (main) view = main->view;
    return main != nullptr;
}

bool camera_take_main_view(CameraView& view)
{
    if (!have_completed) return false;
    have_completed = false;
    view = completed;
    return true;
}


// ---- Shifting the cameras ----

// Shifts a camera matrix. The last step of drawing divides x and y by w, so adding
// "shift * w" to them moves the whole picture by "shift".
static void shift_matrix(float* row_x, float* row_y, const float* row_w, Shift shift)
{
    for (int i = 0; i < 4; ++i)
    {
        row_x[i] += shift.x * row_w[i];
        row_y[i] += shift.y * row_w[i];
    }
}

static void edit_view_buffer(Register* registers, UINT bytes, UINT offset)
{
    using namespace view_buffer;
    ++view_buffers_seen;

    // The game also has cameras for shadows, reflections and the interface. The main ones
    // show perspective and draw at exactly the size DLSS works with.
    const float* projection_w = registers[PROJECTION + 3];
    const bool has_perspective = projection_w[0] == 0 && projection_w[1] == 0 && projection_w[2] == -1 && projection_w[3] == 0;
    const bool has_our_size = registers[RENDER_SIZE][0] == (float)render_size.width && registers[RENDER_SIZE][1] == (float)render_size.height;
    const float* size = registers[RENDER_SIZE];
    const float* z = registers[PROJECTION + 2];
    const bool reversed = z[3] > 0 && z[3] < 10 && fabsf(z[2]) < 0.1f;
    const bool valid = has_perspective && has_our_size && reversed && registers[PROJECTION][0] > 0 &&
                       registers[PROJECTION + 1][1] > 0 && nearly_equal(size[2] * size[0], 1) &&
                       nearly_equal(size[3] * size[1], 1);
    static unsigned samples;
    static bool matched;
    if ((valid && !matched) || (!valid && samples < 8 && (has_perspective || has_our_size)))
    {
        log_line("Primal viewport: %u bytes +%u, %.0fx%.0f (%.5g %.5g), projection w %.4g z %.4g/%.4g, offsets %.4g/%.4g, accepted %d",
                 bytes, offset, size[0], size[1], size[2], size[3], projection_w[2], z[2], z[3],
                 registers[MOTION_OFFSETS][0], registers[MOTION_OFFSETS][1], valid);
        ++samples;
        matched |= valid;
    }
    if (!valid) return;

    // A shift made by the game shows up, with the opposite sign, in the third column.
    const Shift shift_in_buffer = { -registers[PROJECTION][2], -registers[PROJECTION + 1][2] };
    if (!game_shift_known)
    {
        game_shift_known = true;
        previous_game_shift = game_shift;
        game_shift = shift_in_buffer;
    }

    remember_camera(registers);
    if (!settings.method || !upscaler_is_active() || upscaler_status() != UpscalerStatus::Running ||
        scene_finder_resuming()) return;

    Shift shift;
    shift.x = 2 * jitter.x / render_size.width - shift_in_buffer.x;
    shift.y = -2 * jitter.y / render_size.height - shift_in_buffer.y;

    Register* r = registers;
    shift_matrix(r[PROJECTION], r[PROJECTION + 1], r[PROJECTION + 3], shift);
    shift_matrix(r[VIEW_PROJECTION], r[VIEW_PROJECTION + 1], r[VIEW_PROJECTION + 3], shift);
    shift_matrix(r[LOCAL_VIEW_PROJECTION], r[LOCAL_VIEW_PROJECTION + 1], r[LOCAL_VIEW_PROJECTION + 3], shift);

    // The game measures how far things moved by comparing this frame's matrix with the last
    // one's. Both get the same shift, so it cancels out and doesn't look like movement.
    const Shift previous_shift = { shift.x + shift_in_buffer.x - previous_game_shift.x,
                                   shift.y + shift_in_buffer.y - previous_game_shift.y };
    shift_matrix(r[PREVIOUS_LOCAL_VIEW_PROJECTION], r[PREVIOUS_LOCAL_VIEW_PROJECTION + 1],
                 r[PREVIOUS_LOCAL_VIEW_PROJECTION + 3], previous_shift);

    // The inverse has to undo the shift.
    r[INVERSE_PROJECTION][3] -= r[INVERSE_PROJECTION][0] * shift.x;
    r[INVERSE_PROJECTION + 1][3] -= r[INVERSE_PROJECTION + 1][1] * shift.y;

    // Both transforms now have identical jitter: don't subtract Primal's original offset too.
    r[MOTION_OFFSETS][0] = r[MOTION_OFFSETS][1] = 0;
    ++view_buffers_shifted;
}

bool camera_wants_buffer(UINT size)
{
    // RDEF reports the layout length, not the allocation or bound range.
    return size >= view_buffer::SIZE && size <= LARGEST_CAMERA_BUFFER && size % 16 == 0;
}

void camera_edit_buffer(float* numbers, UINT size)
{
    if (render_size.is_empty() || !camera_wants_buffer(size)) return;
    // D3D11.1 constant-buffer ranges start on 16-register boundaries.
    for (UINT offset = 0; offset + view_buffer::SIZE <= size; offset += 256)
    {
        auto* registers = reinterpret_cast<Register*>(numbers + offset / sizeof(float));
        if (registers[view_buffer::PROJECTION + 3][2] == -1 ||
            registers[view_buffer::RENDER_SIZE][0] == float(render_size.width))
            edit_view_buffer(registers, size, offset);
    }
}
