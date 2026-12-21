(function () {
  if (globalThis.__huxeruiAlphaVideoCompositor) {
    return;
  }

  const VS_SOURCE = [
    "attribute vec2 a_pos;",
    "varying vec2 v_uv;",
    "void main() {",
    "  gl_Position = vec4(a_pos, 0.0, 1.0);",
    "  v_uv = vec2((a_pos.x + 1.0) * 0.5, (1.0 - a_pos.y) * 0.5);",
    "}"
  ].join("\n");

  const FS_SOURCE = [
    "precision mediump float;",
    "uniform sampler2D u_src;",
    "uniform vec4 u_rgb_uv;",
    "uniform vec4 u_rgb_clamp;",
    "uniform vec4 u_alpha_uv;",
    "uniform vec4 u_alpha_clamp;",
    "uniform vec4 u_options;",
    "varying vec2 v_uv;",
    "void main() {",
    "  vec2 rgb_coord = clamp(u_rgb_uv.xy + v_uv * u_rgb_uv.zw, u_rgb_clamp.xy, u_rgb_clamp.zw);",
    "  vec2 alpha_coord = clamp(u_alpha_uv.xy + v_uv * u_alpha_uv.zw, u_alpha_clamp.xy, u_alpha_clamp.zw);",
    "  vec3 rgb = texture2D(u_src, rgb_coord).rgb;",
    "  vec3 alpha_rgb = texture2D(u_src, alpha_coord).rgb;",
    "  float a = clamp(dot(alpha_rgb, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);",
    "  if (a <= u_options.y) {",
    "    gl_FragColor = vec4(0.0, 0.0, 0.0, 0.0);",
    "    return;",
    "  }",
    "  vec3 out_rgb = (u_options.x > 0.5) ? min(rgb, vec3(a)) : (rgb * a);",
    "  gl_FragColor = vec4(out_rgb, a);",
    "}"
  ].join("\n");

  let nextId = 1;
  const instances = new Map();

  function compileShader(gl, type, source) {
    const shader = gl.createShader(type);
    if (!shader) {
      throw new Error("WebGL createShader returned null");
    }
    gl.shaderSource(shader, source);
    gl.compileShader(shader);
    if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) {
      const log = gl.getShaderInfoLog(shader) || "unknown error";
      gl.deleteShader(shader);
      throw new Error("WebGL shader compile failed: " + log);
    }
    return shader;
  }

  function initGl(inst, width, height) {
    if (!inst.canvas) {
      if (typeof document !== "undefined" && document.createElement) {
        inst.canvas = document.createElement("canvas");
      } else if (typeof OffscreenCanvas !== "undefined") {
        inst.canvas = new OffscreenCanvas(width, height);
      } else {
        throw new Error("Neither HTMLCanvasElement nor OffscreenCanvas is available");
      }
      if (inst.canvas.addEventListener) {
        inst.canvas.addEventListener("webglcontextlost", function (event) {
          event.preventDefault();
          inst.gl = null;
          inst.program = null;
          inst.srcTex = null;
          inst.vbo = null;
        });
      }
    }

    if (inst.canvas.width !== width || inst.canvas.height !== height) {
      inst.canvas.width = width;
      inst.canvas.height = height;
    }

    if (inst.gl && !inst.gl.isContextLost() && inst.program) {
      return;
    }

    const attrs = {
      alpha: true,
      premultipliedAlpha: true,
      antialias: false,
      depth: false,
      stencil: false,
      preserveDrawingBuffer: true
    };
    const gl = inst.canvas.getContext("webgl2", attrs) || inst.canvas.getContext("webgl", attrs);
    if (!gl) {
      throw new Error("Failed to acquire WebGL2 or WebGL1 context for alpha video compositing");
    }

    const vs = compileShader(gl, gl.VERTEX_SHADER, VS_SOURCE);
    const fs = compileShader(gl, gl.FRAGMENT_SHADER, FS_SOURCE);
    const program = gl.createProgram();
    gl.attachShader(program, vs);
    gl.attachShader(program, fs);
    gl.linkProgram(program);
    gl.deleteShader(vs);
    gl.deleteShader(fs);
    if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
      const log = gl.getProgramInfoLog(program) || "unknown error";
      gl.deleteProgram(program);
      throw new Error("WebGL program link failed: " + log);
    }

    const vbo = gl.createBuffer();
    gl.bindBuffer(gl.ARRAY_BUFFER, vbo);
    gl.bufferData(
      gl.ARRAY_BUFFER,
      new Float32Array([-1, -1, 1, -1, -1, 1, 1, 1]),
      gl.STATIC_DRAW
    );
    gl.bindBuffer(gl.ARRAY_BUFFER, null);

    const srcTex = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, srcTex);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.bindTexture(gl.TEXTURE_2D, null);

    inst.gl = gl;
    inst.program = program;
    inst.vbo = vbo;
    inst.srcTex = srcTex;
    inst.aPos = gl.getAttribLocation(program, "a_pos");
    inst.uSrc = gl.getUniformLocation(program, "u_src");
    inst.uRgbUv = gl.getUniformLocation(program, "u_rgb_uv");
    inst.uRgbClamp = gl.getUniformLocation(program, "u_rgb_clamp");
    inst.uAlphaUv = gl.getUniformLocation(program, "u_alpha_uv");
    inst.uAlphaClamp = gl.getUniformLocation(program, "u_alpha_clamp");
    inst.uOptions = gl.getUniformLocation(program, "u_options");
  }

  function releaseGl(inst) {
    if (inst.gl && !inst.gl.isContextLost()) {
      if (inst.srcTex) inst.gl.deleteTexture(inst.srcTex);
      if (inst.vbo) inst.gl.deleteBuffer(inst.vbo);
      if (inst.program) inst.gl.deleteProgram(inst.program);
    }
    inst.gl = null;
    inst.program = null;
    inst.vbo = null;
    inst.srcTex = null;
  }

  globalThis.__huxeruiAlphaVideoCompositor = {
    create: function () {
      const id = nextId++;
      instances.set(id, { canvas: null, gl: null, program: null, vbo: null, srcTex: null });
      return id;
    },

    composite: function (
      id,
      srcFrame,
      outW,
      outH,
      rgbX, rgbY, rgbW, rgbH,
      rgbMinX, rgbMinY, rgbMaxX, rgbMaxY,
      alphaX, alphaY, alphaW, alphaH,
      alphaMinX, alphaMinY, alphaMaxX, alphaMaxY,
      colorMode,
      alphaCutoff
    ) {
      if (typeof VideoFrame === "undefined") {
        throw new Error("WebCodecs VideoFrame is unavailable in this browser");
      }
      const inst = instances.get(id);
      if (!inst) {
        throw new Error("Invalid Web AlphaCompositor instance handle");
      }
      initGl(inst, outW, outH);
      const gl = inst.gl;

      gl.viewport(0, 0, outW, outH);
      gl.disable(gl.BLEND);
      gl.disable(gl.DEPTH_TEST);
      gl.disable(gl.CULL_FACE);
      gl.disable(gl.SCISSOR_TEST);

      gl.useProgram(inst.program);
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, inst.srcTex);
      gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, srcFrame);

      gl.uniform1i(inst.uSrc, 0);
      gl.uniform4f(inst.uRgbUv, rgbX, rgbY, rgbW, rgbH);
      gl.uniform4f(inst.uRgbClamp, rgbMinX, rgbMinY, rgbMaxX, rgbMaxY);
      gl.uniform4f(inst.uAlphaUv, alphaX, alphaY, alphaW, alphaH);
      gl.uniform4f(inst.uAlphaClamp, alphaMinX, alphaMinY, alphaMaxX, alphaMaxY);
      gl.uniform4f(inst.uOptions, colorMode, alphaCutoff, 0.0, 0.0);

      gl.bindBuffer(gl.ARRAY_BUFFER, inst.vbo);
      gl.enableVertexAttribArray(inst.aPos);
      gl.vertexAttribPointer(inst.aPos, 2, gl.FLOAT, false, 0, 0);
      gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
      gl.disableVertexAttribArray(inst.aPos);
      gl.bindBuffer(gl.ARRAY_BUFFER, null);
      gl.bindTexture(gl.TEXTURE_2D, null);
      gl.flush();

      const opts = {
        timestamp: typeof srcFrame.timestamp === "number" ? srcFrame.timestamp : 0,
        alpha: "keep"
      };
      if (typeof srcFrame.duration === "number" && srcFrame.duration > 0) {
        opts.duration = srcFrame.duration;
      }
      return new VideoFrame(inst.canvas, opts);
    },

    reset: function (id) {
      const inst = instances.get(id);
      if (!inst) return;
      releaseGl(inst);
    },

    destroy: function (id) {
      const inst = instances.get(id);
      if (!inst) return;
      releaseGl(inst);
      inst.canvas = null;
      instances.delete(id);
    }
  };
})();
