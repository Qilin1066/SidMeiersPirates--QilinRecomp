#pragma once

#include "d3d9_one_thread.hpp"
#include "blurred_sides.hpp"
#include "d3d9_renderer.hpp"

#include <functional>
#include <string_view>

// A Renderer between the front end and the real one that draws the game's picture better than it asked for: at a
// multiple of its size, a part of it elsewhere, its scene small and jittered for FSR 3, textures sampled with more
// anisotropy or exchanged for others. The guest sees none of it: every size it set and reads is its own.
// With nothing asked for, every call goes through as it came.
namespace pirates::d3d9 {

// Where the picture's whole goes in the picture, in fractions of it. Draws only.
struct PictureView {
    float x{};
    float y{};
    float width{1};
    float height{1};
    bool operator==(const PictureView&) const = default;
};

struct DrawPlan {
    bool skip{};
    PictureView view{};
    bool spills{};   // Drawn past the sides of a viewport that is the whole picture, as far as the picture goes.
    float slide{};   // For what lies past the sides of a whole viewport, where a card cuts everything off: how far to the
                     // right, in viewports, it is drawn within, by a viewport that stands as much further left.
    float drop{};    // The same for what lies above or below: how far down.
    bool refine{};   // A surface of the scene: more anisotropy may be used.
    bool fills_x{};  // It reaches from side to side of a viewport that is the whole picture: its border is to look as at
    bool fills_y{};  // the guest's own size, without a line of what lies beside it in its texture. And from top to bottom.
    bool edged{};    // ... and shows its texture once at most: that is not to repeat at the border, where the game's own size
                     // mixes the texture's other side into the first pixel.
    bool exact{};    // Its vertices are the guest's own pixels, and allow for Direct3D 9's half a pixel themselves.
    bool enlarge{};  // Its textures by Program::fine, where they are larger than they are.
};

// FSR 3's way to draw a scene: in the top left of the picture, moved by less than a pixel.
struct SceneTarget {
    std::uint32_t width{};
    std::uint32_t height{};
    float jitter_x{};
    float jitter_y{};
    float lod_bias{};
    bool operator==(const SceneTarget&) const = default;
};

// What a texture is, for whoever exchanges it: a hash of its first level as the guest wrote it, in D3D9's layout.
struct TextureFacts {
    ImageDesc description;
    std::uint64_t hash{};
};
// A texture to draw in another's place. Not settled: ask again at a later draw.
struct TextureChange {
    std::shared_ptr<Image> image;
    bool settled{true};
};

// Sees what is drawn of a scene, as it reaches the renderer behind.
class SceneTap {
public:
    virtual ~SceneTap() = default;
    // While a scene is set, after each draw into the picture. The spans are good only for the call.
    virtual void drawn(const DrawCall& call) = 0;
    virtual void forgotten(std::uint64_t identity) noexcept = 0; // That buffer goes now.
};

class PictureRenderer final : public Renderer {
public:
    explicit PictureRenderer(Renderer& inner);
    ~PictureRenderer() override;

    // The size of the guest's picture: images of it made for drawing are the picture's, and its depth.
    void set_picture(std::uint32_t width, std::uint32_t height);
    // The picture in multiples of that size, from now on. What was drawn stays, resized. False if there is no memory
    // or no such image, and nothing has changed.
    [[nodiscard]] bool set_scale(std::uint32_t x, std::uint32_t y);
    [[nodiscard]] std::uint32_t scale_x() const noexcept { return scale_x_; }
    [[nodiscard]] std::uint32_t scale_y() const noexcept { return scale_y_; }
    // What the guest draws into with 8 bits a color or fewer and no alpha (the picture, the sea's mirror, shadows) has 10
    // from now on, or again what it asked for. False as above.
    [[nodiscard]] bool set_fine_colors(bool fine);
    [[nodiscard]] bool fine_colors() const noexcept { return fine_; }
    void set_anisotropy(std::uint32_t most) noexcept {
        const one_thread::Use use("set_anisotropy");
        anisotropy_ = most;
    }
    // How far the smaller levels of the scene's textures are put off: below 0 they stay finer for longer.
    void set_detail(float bias) noexcept {
        const one_thread::Use use("set_detail");
        detail_ = bias;
    }
    // Asked for the smaller levels of a texture of the scene that has none, until it is settled: the same texture with
    // them. Null: none gets any.
    void set_levels(std::function<TextureChange(Renderer&, const TextureFacts&, const ImageView&)> levels);
    // Until set to null, draws into the picture go where FSR 3 wants them.
    void set_scene(const std::optional<SceneTarget>& scene) noexcept {
        const one_thread::Use use("set_scene");
        scene_ = scene;
    }
    void set_tap(SceneTap* tap) noexcept { tap_ = tap; }
    // Asked once for each texture that is drawn with, and again after a new call of this. Null: none is exchanged.
    void set_textures(std::function<TextureChange(Renderer&, const TextureFacts&, const ImageView&)> change);
    // Whether the guest is about to draw its whole picture a second time: a target made then is scaled as the picture is.
    void set_copies(std::function<bool()> of_copy) { of_copy_ = std::move(of_copy); }
    // Asked before the guest reads an image back: the shape of the picture if it is one that is to stand still behind
    // something, and 0 of any other. The texture the guest then writes the same pixels to shows the picture as finely as
    // it was drawn.
    void set_frozen(std::function<float(const ImageView&)> shape) { freezes_ = std::move(shape); }
    // The shape of the picture that such a texture holds, 0 of any other.
    [[nodiscard]] static float frozen(const std::shared_ptr<Image>& image) noexcept;
    // Where a film goes that the guest copies over its whole picture: asked for each of its pictures. What of it lies past
    // the picture isn't shown.
    void set_films(std::function<PictureView(const Image&)> place) { film_ = std::move(place); }
    // Draws a part of such a film in the copy's place, both of them the images of the renderer behind. False: it is copied.
    using FilmDrawing = std::function<bool(Renderer&, const ImageView& film, const Rect& part, const ImageView& picture, const Rect& place)>;
    void set_film_drawing(FilmDrawing draw) { film_drawing_ = std::move(draw); }
    // For the next draw, which takes it with it.
    void plan(const DrawPlan& plan) noexcept {
        const one_thread::Use use("plan");
        plan_ = plan;
    }
    // A clear of a part of the picture goes there too.
    void set_part_view(const PictureView& view) noexcept {
        const one_thread::Use use("set_part_view");
        part_view_ = view;
    }

    // Whether the draw goes to the guest's picture, and not to a texture.
    [[nodiscard]] bool draws_picture(const DrawCall& call) const noexcept;
    // What is beside `view` in the picture, or above and below it, black; or what is in it, blurred.
    void black_sides(const std::shared_ptr<Image>& picture, const PictureView& view, bool blurred = false);
    // The same of a texture the picture was drawn into.
    void copy_sides(const std::shared_ptr<Image>& copy, const PictureView& view, bool blurred);
    // How often the guest wrote the image's first level: a film's grows with each frame.
    [[nodiscard]] static std::uint32_t writes(const std::shared_ptr<Image>& image) noexcept;
    // Whether the rows from one part of its height to another, 0 to 1, were black when it was last written. Known of an
    // image that is written over and over.
    [[nodiscard]] static bool dark(const Image& image, float from, float to) noexcept;
    // The renderer's own image, for finish_vulkan_frame.
    [[nodiscard]] static std::shared_ptr<Image> inner(const std::shared_ptr<Image>& image) noexcept;
    [[nodiscard]] static ImageView inner(const ImageView& view) noexcept { return {inner(view.image), view.level, view.face}; }
    // Lets go of what the last draw used.
    void release_call();

    [[nodiscard]] bool supports_image(const ImageDesc& description) const override;
    [[nodiscard]] std::shared_ptr<Image> create_image(const ImageDesc& description) override;
    std::uint32_t write_image(const ImageView& destination, const ImageRegion& region, std::span<const std::byte> bytes,
                              std::uint32_t row_pitch, std::uint32_t slice_pitch) override;
    std::uint32_t read_image(const ImageView& source, std::span<std::byte> tight_bytes) override;
    std::uint32_t copy_image(const ImageView& source, const Rect& source_rect, const ImageView& destination,
                             const Rect& destination_rect, CopyFilter filter) override;
    std::uint32_t clear(const Targets& targets, std::span<const Rect> rects, std::uint32_t flags, std::uint32_t argb,
                        float z, std::uint32_t stencil) override;
    std::uint32_t draw(const DrawCall& call) override;
    void forget_buffer(std::uint64_t identity) noexcept override {
        if (tap_) tap_->forgotten(identity);
        inner_.forget_buffer(identity);
    }
    void flush() override { inner_.flush(); }
    [[nodiscard]] std::uint64_t mark() override { return inner_.mark(); }
    [[nodiscard]] bool reached(std::uint64_t point) override { return inner_.reached(point); }
    [[nodiscard]] std::uint64_t begin_occlusion() override { return inner_.begin_occlusion(); }
    void end_occlusion(std::uint64_t query) override { inner_.end_occlusion(query); }
    [[nodiscard]] std::optional<std::uint64_t> occlusion(std::uint64_t query) override;
    void forget_occlusion(std::uint64_t query) noexcept override { inner_.forget_occlusion(query); }
    [[nodiscard]] std::vector<std::byte> save_pipelines() const override { return inner_.save_pipelines(); }
    void prepare_pipelines(std::span<const std::byte> saved,
                           const std::function<ProgramRef(std::uint64_t)>& find) override {
        inner_.prepare_pipelines(saved, find);
    }

private:
    // The draw's place in clip space moved to the right and down by so many viewports. False: its program has no such
    // constant.
    [[nodiscard]] bool slide(float right, float down);
    class Wrapped;
    struct Box;

    [[nodiscard]] static Wrapped& wrapped(const std::shared_ptr<Image>& image) noexcept;
    [[nodiscard]] bool of_picture(const ImageDesc& description) const noexcept;
    [[nodiscard]] std::shared_ptr<Image> make(const ImageDesc& description, bool scaled, std::uint32_t x, std::uint32_t y);
    [[nodiscard]] bool remake(std::uint32_t x, std::uint32_t y, bool fine);
    // It isn't of the size or the format that the guest reads and writes.
    [[nodiscard]] bool differs(const Wrapped& image) const noexcept;
    [[nodiscard]] bool is_picture(const Wrapped& image) const noexcept;
    [[nodiscard]] Rect scaled_rect(const Wrapped& image, const Rect& rect) const noexcept;
    [[nodiscard]] Box place(const Wrapped& target, const Box& game, const PictureView& view) const noexcept;
    [[nodiscard]] std::shared_ptr<Image> plain_copy(const Wrapped& image);
    void fill_sides(const std::shared_ptr<Image>& image, std::int32_t width, std::int32_t height, const PictureView& view, bool blurred);
    void freeze(const Wrapped& image, std::span<const std::byte> bytes, float shape);
    [[nodiscard]] bool same_as_frozen(const ImageDesc& description, const ImageRegion& region, std::span<const std::byte> bytes,
                                      std::uint32_t row_pitch) const;
    void take_targets(const Targets& from);
    const std::shared_ptr<Image>& drawn_texture(const std::shared_ptr<Image>& texture, bool scene, SamplerState& sampler);
    void refine(SamplerState& sampler, const Image& texture) const noexcept;

    Renderer& inner_;
    std::uint32_t width_{};
    std::uint32_t height_{};
    std::uint32_t scale_x_{1};
    std::uint32_t scale_y_{1};
    bool fine_{};
    std::uint32_t anisotropy_{1};
    std::optional<SceneTarget> scene_;
    SceneTap* tap_{};
    DrawPlan plan_;
    PictureView part_view_;
    std::function<TextureChange(Renderer&, const TextureFacts&, const ImageView&)> change_;
    std::uint64_t change_epoch_{1};
    std::function<TextureChange(Renderer&, const TextureFacts&, const ImageView&)> levels_;
    std::uint64_t levels_epoch_{1};
    float detail_{};
    std::vector<std::weak_ptr<Wrapped>> scaled_;
    std::function<bool()> of_copy_;
    std::function<PictureView(const Image&)> film_;
    FilmDrawing film_drawing_;
    std::function<float(const ImageView&)> freezes_;
    struct Frozen { // The last picture read back to stand still, until it is written to its texture.
        float shape{};
        std::uint32_t width{};
        std::uint32_t height{};
        std::vector<std::uint32_t> some; // Of its pixels, as the guest got them.
        std::shared_ptr<Image> image;    // As it was drawn; none at the guest's own size.
    };
    Frozen frozen_;
    DrawCall call_; // The last draw as it was passed on: shared pointers are only counted when they change.
    std::uint32_t held_{}; // Its textures that are set, a bit each.
    std::vector<std::byte> scratch_;
    std::vector<Rect> rects_;
    BlurredSides blurred_;
    std::vector<std::byte> slid_; // slide()'s constants.
};

} // namespace pirates::d3d9
