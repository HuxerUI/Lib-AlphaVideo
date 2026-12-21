#include "compositor/compositor.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <huxerui/android/external_texture.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace huxerui::alphavideo::detail {

namespace {

constexpr EGLint kEglOpenGlEs3Bit = 0x0040;

constexpr const char* kVertexShaderSource = R"GLSL(
#version 100
attribute vec2 a_pos;
varying vec2 v_logical_uv;
void main() {
  gl_Position = vec4(a_pos, 0.0, 1.0);
  // Output FBO uses Origin::BottomLeft: y=+1 is top edge (logical_uv.y = 0), y=-1 is bottom edge (logical_uv.y = 1).
  v_logical_uv = vec2((a_pos.x + 1.0) * 0.5, (1.0 - a_pos.y) * 0.5);
}
)GLSL";

constexpr const char* kFragmentShaderSource = R"GLSL(
#version 100
precision mediump float;
uniform sampler2D u_src;
uniform vec4 u_rgb_uv;
uniform vec4 u_rgb_clamp;
uniform vec4 u_alpha_uv;
uniform vec4 u_alpha_clamp;
uniform vec4 u_options;
varying vec2 v_logical_uv;

void main() {
  vec2 rgb_tl = clamp(u_rgb_uv.xy + v_logical_uv * u_rgb_uv.zw, u_rgb_clamp.xy, u_rgb_clamp.zw);
  vec2 alpha_tl = clamp(u_alpha_uv.xy + v_logical_uv * u_alpha_uv.zw, u_alpha_clamp.xy, u_alpha_clamp.zw);

  // Android GlFrame always uses Origin::BottomLeft (v = 0 at logical bottom edge).
  vec2 rgb_gl = vec2(rgb_tl.x, 1.0 - rgb_tl.y);
  vec2 alpha_gl = vec2(alpha_tl.x, 1.0 - alpha_tl.y);

  vec3 rgb = texture2D(u_src, rgb_gl).rgb;
  vec3 alpha_rgb = texture2D(u_src, alpha_gl).rgb;
  float a = clamp(dot(alpha_rgb, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
  if (a <= u_options.y) {
    gl_FragColor = vec4(0.0, 0.0, 0.0, 0.0);
    return;
  }
  vec3 out_rgb = (u_options.x > 0.5) ? min(rgb, vec3(a)) : (rgb * a);
  gl_FragColor = vec4(out_rgb, a);
}
)GLSL";

class CurrentEglGuard {
public:
  CurrentEglGuard(EGLDisplay display, EGLSurface surface, EGLContext context) noexcept
      : prev_display_(eglGetCurrentDisplay()),
        prev_draw_(eglGetCurrentSurface(EGL_DRAW)),
        prev_read_(eglGetCurrentSurface(EGL_READ)),
        prev_context_(eglGetCurrentContext()),
        active_display_(display) {
    made_current_ = (eglMakeCurrent(display, surface, surface, context) == EGL_TRUE);
  }

  ~CurrentEglGuard() {
    if (!made_current_) {
      return;
    }
    if (prev_display_ != EGL_NO_DISPLAY && prev_context_ != EGL_NO_CONTEXT) {
      eglMakeCurrent(prev_display_, prev_draw_, prev_read_, prev_context_);
    } else if (active_display_ != EGL_NO_DISPLAY) {
      eglMakeCurrent(active_display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
  }

  bool Ok() const noexcept { return made_current_; }

private:
  EGLDisplay prev_display_ = EGL_NO_DISPLAY;
  EGLSurface prev_draw_ = EGL_NO_SURFACE;
  EGLSurface prev_read_ = EGL_NO_SURFACE;
  EGLContext prev_context_ = EGL_NO_CONTEXT;
  EGLDisplay active_display_ = EGL_NO_DISPLAY;
  bool made_current_ = false;
};

struct ImportedTextureGuard {
  GLuint tex = 0;
  ~ImportedTextureGuard() {
    if (tex != 0) {
      glDeleteTextures(1, &tex);
    }
  }
};

GLuint CompileShader(GLenum type, const char* source, std::string& error) {
  const GLuint shader = glCreateShader(type);
  if (shader == 0) {
    error = "glCreateShader failed";
    return 0;
  }
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint ok = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (ok != GL_TRUE) {
    GLint log_len = 0;
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &log_len);
    std::string log(static_cast<std::size_t>(log_len > 0 ? log_len : 1), '\0');
    glGetShaderInfoLog(shader, log_len, nullptr, log.data());
    error = "GLES alpha shader compilation failed: " + log;
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

class AndroidGlesAlphaCompositor final : public AlphaCompositor {
public:
  AndroidGlesAlphaCompositor() = default;
  ~AndroidGlesAlphaCompositor() override {
    Reset();
    ReleaseEgl();
  }

  CompositeResult Composite(
      const ExternalTexture& source,
      const AlphaVideoSource& spec,
      const std::optional<ParsedAlphaDescriptor>& parsed_metadata) override {
    std::shared_ptr<const android::GlFrame> frame;
    if (const auto* stream = dynamic_cast<const android::SurfaceStreamTexture*>(&source)) {
      frame = stream->AcquireFrame();
    } else if (const auto* gl = dynamic_cast<const android::GlTexture*>(&source)) {
      frame = gl->AcquireFrame();
    } else {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = "Android AlphaCompositor expects a SurfaceStreamTexture or GlTexture source",
      };
    }

    if (!frame) {
      return CompositeResult{.status = CompositeStatus::NoFrame};
    }

    const int src_w = frame->PixelWidth();
    const int src_h = frame->PixelHeight();
    const auto resolved = ResolveCompositeParams(src_w, src_h, spec, parsed_metadata);
    if (!resolved.Succeeded()) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = resolved.error};
    }
    const ResolvedCompositeParams& params = *resolved.params;

    std::string err;
    if (!EnsureEgl(err)) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = std::move(err)};
    }

    CurrentEglGuard egl_guard(display_, pbuffer_, context_);
    if (!egl_guard.Ok()) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = "eglMakeCurrent failed in Android AlphaCompositor",
      };
    }

    if (!EnsurePipelineAndTargets(params.output_width, params.output_height, err)) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = std::move(err)};
    }

    ImportedTextureGuard imported;
    try {
      imported.tex = static_cast<GLuint>(frame->ImportCurrent());
    } catch (const std::exception& ex) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = std::string("GlFrame::ImportCurrent failed: ") + ex.what(),
      };
    }

    // Ping-pong across 2 FBO color attachments to avoid Mali/Adreno EGL_BAD_ACCESS when
    // consecutively exporting the exact same GLuint to GlTexture::PublishCurrent().
    const std::size_t slot = ping_pong_index_;
    ping_pong_index_ = (ping_pong_index_ + 1U) % kPingPongCount;

    glBindFramebuffer(GL_FRAMEBUFFER, dst_fbos_[slot]);
    glViewport(0, 0, params.output_width, params.output_height);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);

    glUseProgram(program_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, imported.tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glUniform1i(u_src_, 0);
    glUniform4f(u_rgb_uv_, params.rgb_uv.x, params.rgb_uv.y, params.rgb_uv.width, params.rgb_uv.height);
    glUniform4f(u_rgb_clamp_, params.rgb_uv_min.x, params.rgb_uv_min.y, params.rgb_uv_max.x, params.rgb_uv_max.y);
    glUniform4f(u_alpha_uv_, params.alpha_uv.x, params.alpha_uv.y, params.alpha_uv.width, params.alpha_uv.height);
    glUniform4f(
        u_alpha_clamp_, params.alpha_uv_min.x, params.alpha_uv_min.y, params.alpha_uv_max.x, params.alpha_uv_max.y);
    glUniform4f(
        u_options_,
        params.color_mode == AlphaColorMode::Premultiplied ? 1.0F : 0.0F,
        params.alpha_cutoff,
        0.0F,
        0.0F);

    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo_);
    glEnableVertexAttribArray(static_cast<GLuint>(a_pos_));
    glVertexAttribPointer(static_cast<GLuint>(a_pos_), 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(static_cast<GLuint>(a_pos_));
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glFinish();

    try {
      output_texture_->PublishCurrent(android::GlTexture::Frame{
          .texture_name = static_cast<std::uint32_t>(dst_textures_[slot]),
          .pixel_width = params.output_width,
          .pixel_height = params.output_height,
          .acquire_fence_fd = -1,
          .origin = android::GlTexture::Origin::BottomLeft,
          .alpha = android::GlTexture::Alpha::Premultiplied,
      });
    } catch (const std::exception& ex) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = std::string("android::GlTexture::PublishCurrent failed: ") + ex.what(),
      };
    }

    return CompositeResult{
        .status = CompositeStatus::Published,
        .output = output_texture_,
        .resolved = params,
    };
  }

  void Reset() noexcept override {
    if (output_texture_) {
      output_texture_->Finish();
      output_texture_.reset();
    }
    if (display_ != EGL_NO_DISPLAY && pbuffer_ != EGL_NO_SURFACE && context_ != EGL_NO_CONTEXT) {
      CurrentEglGuard egl_guard(display_, pbuffer_, context_);
      if (egl_guard.Ok()) {
        DestroyTargets();
      }
    }
    dst_w_ = 0;
    dst_h_ = 0;
    ping_pong_index_ = 0;
  }

private:
  static constexpr std::size_t kPingPongCount = 2;

  void DestroyTargets() noexcept {
    if (dst_fbos_[0] != 0 || dst_fbos_[1] != 0) {
      glDeleteFramebuffers(static_cast<GLsizei>(kPingPongCount), dst_fbos_.data());
      dst_fbos_.fill(0);
    }
    if (dst_textures_[0] != 0 || dst_textures_[1] != 0) {
      glDeleteTextures(static_cast<GLsizei>(kPingPongCount), dst_textures_.data());
      dst_textures_.fill(0);
    }
  }

  void ReleaseEgl() noexcept {
    if (display_ != EGL_NO_DISPLAY && pbuffer_ != EGL_NO_SURFACE && context_ != EGL_NO_CONTEXT) {
      CurrentEglGuard egl_guard(display_, pbuffer_, context_);
      if (egl_guard.Ok()) {
        DestroyTargets();
        if (quad_vbo_ != 0) {
          glDeleteBuffers(1, &quad_vbo_);
          quad_vbo_ = 0;
        }
        if (program_ != 0) {
          glDeleteProgram(program_);
          program_ = 0;
        }
      }
    }
    if (display_ != EGL_NO_DISPLAY) {
      if (context_ != EGL_NO_CONTEXT) {
        eglDestroyContext(display_, context_);
        context_ = EGL_NO_CONTEXT;
      }
      if (pbuffer_ != EGL_NO_SURFACE) {
        eglDestroySurface(display_, pbuffer_);
        pbuffer_ = EGL_NO_SURFACE;
      }
      display_ = EGL_NO_DISPLAY;
    }
    is_es3_ = false;
  }

  bool EnsureEgl(std::string& error) {
    if (display_ != EGL_NO_DISPLAY && pbuffer_ != EGL_NO_SURFACE && context_ != EGL_NO_CONTEXT) {
      return true;
    }

    display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display_ == EGL_NO_DISPLAY) {
      error = "eglGetDisplay(EGL_DEFAULT_DISPLAY) failed";
      return false;
    }
    if (eglInitialize(display_, nullptr, nullptr) != EGL_TRUE) {
      error = "eglInitialize failed";
      display_ = EGL_NO_DISPLAY;
      return false;
    }

    auto try_create = [&](EGLint renderable_type, EGLint client_version) -> bool {
      const EGLint cfg_attrs[] = {
          EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
          EGL_RENDERABLE_TYPE, renderable_type,
          EGL_RED_SIZE, 8,
          EGL_GREEN_SIZE, 8,
          EGL_BLUE_SIZE, 8,
          EGL_ALPHA_SIZE, 8,
          EGL_NONE,
      };
      EGLConfig config = nullptr;
      EGLint num_configs = 0;
      if (eglChooseConfig(display_, cfg_attrs, &config, 1, &num_configs) != EGL_TRUE || num_configs <= 0) {
        return false;
      }
      const EGLint pbuf_attrs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
      EGLSurface surf = eglCreatePbufferSurface(display_, config, pbuf_attrs);
      if (surf == EGL_NO_SURFACE) {
        return false;
      }
      const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, client_version, EGL_NONE};
      EGLContext ctx = eglCreateContext(display_, config, EGL_NO_CONTEXT, ctx_attrs);
      if (ctx == EGL_NO_CONTEXT) {
        eglDestroySurface(display_, surf);
        return false;
      }
      pbuffer_ = surf;
      context_ = ctx;
      is_es3_ = (client_version >= 3);
      return true;
    };

    if (!try_create(kEglOpenGlEs3Bit, 3) && !try_create(EGL_OPENGL_ES2_BIT, 2)) {
      error = "Failed to create EGL OpenGL ES 3.0 or 2.0 context for alpha compositing";
      display_ = EGL_NO_DISPLAY;
      return false;
    }
    return true;
  }

  bool EnsurePipelineAndTargets(int width, int height, std::string& error) {
    if (program_ == 0) {
      const GLuint vs = CompileShader(GL_VERTEX_SHADER, kVertexShaderSource, error);
      if (vs == 0) {
        return false;
      }
      const GLuint fs = CompileShader(GL_FRAGMENT_SHADER, kFragmentShaderSource, error);
      if (fs == 0) {
        glDeleteShader(vs);
        return false;
      }
      program_ = glCreateProgram();
      glAttachShader(program_, vs);
      glAttachShader(program_, fs);
      glLinkProgram(program_);
      glDeleteShader(vs);
      glDeleteShader(fs);

      GLint linked = GL_FALSE;
      glGetProgramiv(program_, GL_LINK_STATUS, &linked);
      if (linked != GL_TRUE) {
        GLint log_len = 0;
        glGetProgramiv(program_, GL_INFO_LOG_LENGTH, &log_len);
        std::string log(static_cast<std::size_t>(log_len > 0 ? log_len : 1), '\0');
        glGetProgramInfoLog(program_, log_len, nullptr, log.data());
        error = "GLES alpha shader link failed: " + log;
        glDeleteProgram(program_);
        program_ = 0;
        return false;
      }

      a_pos_ = glGetAttribLocation(program_, "a_pos");
      u_src_ = glGetUniformLocation(program_, "u_src");
      u_rgb_uv_ = glGetUniformLocation(program_, "u_rgb_uv");
      u_rgb_clamp_ = glGetUniformLocation(program_, "u_rgb_clamp");
      u_alpha_uv_ = glGetUniformLocation(program_, "u_alpha_uv");
      u_alpha_clamp_ = glGetUniformLocation(program_, "u_alpha_clamp");
      u_options_ = glGetUniformLocation(program_, "u_options");

      constexpr float kQuadVerts[8] = {
          -1.0F, -1.0F,
           1.0F, -1.0F,
          -1.0F,  1.0F,
           1.0F,  1.0F,
      };
      glGenBuffers(1, &quad_vbo_);
      glBindBuffer(GL_ARRAY_BUFFER, quad_vbo_);
      glBufferData(GL_ARRAY_BUFFER, sizeof(kQuadVerts), kQuadVerts, GL_STATIC_DRAW);
      glBindBuffer(GL_ARRAY_BUFFER, 0);
    }

    if (dst_w_ == width && dst_h_ == height && output_texture_ && dst_textures_[0] != 0) {
      return true;
    }

    if (output_texture_) {
      output_texture_->Finish();
      output_texture_.reset();
    }
    DestroyTargets();

    glGenTextures(static_cast<GLsizei>(kPingPongCount), dst_textures_.data());
    glGenFramebuffers(static_cast<GLsizei>(kPingPongCount), dst_fbos_.data());
    const GLint internal_format = is_es3_ ? GL_RGBA8 : GL_RGBA;

    for (std::size_t i = 0; i < kPingPongCount; ++i) {
      glBindTexture(GL_TEXTURE_2D, dst_textures_[i]);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexImage2D(GL_TEXTURE_2D, 0, internal_format, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

      glBindFramebuffer(GL_FRAMEBUFFER, dst_fbos_[i]);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst_textures_[i], 0);
      const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      if (status != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        DestroyTargets();
        error = "GLES composite FBO incomplete (status=" + std::to_string(status) + ")";
        return false;
      }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);

    output_texture_ = std::make_shared<android::GlTexture>(
        Size{static_cast<float>(width), static_cast<float>(height)});
    dst_w_ = width;
    dst_h_ = height;
    ping_pong_index_ = 0;
    return true;
  }

  EGLDisplay display_ = EGL_NO_DISPLAY;
  EGLSurface pbuffer_ = EGL_NO_SURFACE;
  EGLContext context_ = EGL_NO_CONTEXT;
  bool is_es3_ = false;

  GLuint program_ = 0;
  GLuint quad_vbo_ = 0;
  GLint a_pos_ = -1;
  GLint u_src_ = -1;
  GLint u_rgb_uv_ = -1;
  GLint u_rgb_clamp_ = -1;
  GLint u_alpha_uv_ = -1;
  GLint u_alpha_clamp_ = -1;
  GLint u_options_ = -1;

  std::array<GLuint, kPingPongCount> dst_textures_{0, 0};
  std::array<GLuint, kPingPongCount> dst_fbos_{0, 0};
  std::size_t ping_pong_index_ = 0;
  int dst_w_ = 0;
  int dst_h_ = 0;

  std::shared_ptr<android::GlTexture> output_texture_;
};

} // namespace

std::unique_ptr<AlphaCompositor> CreatePlatformCompositor() {
  return std::make_unique<AndroidGlesAlphaCompositor>();
}

} // namespace huxerui::alphavideo::detail
