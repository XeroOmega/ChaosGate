@group(0) @binding(0) var tex: texture_2d<f32>;
@group(0) @binding(1) var samp: sampler;

// ChaosGate Smooth Fields. The overlay writes these two at load: Fragment Ultrawide's scene remap (u * k + (1 - k) / 2
// for frame-shaped textures), or 1 and 0 when it is off. The odd values only mark the words to rewrite.
const CG_REMAP_K: f32 = 0.123456789;
const CG_REMAP_B: f32 = 0.987654321;
// Also written at load, from overlay.ini [smoothfields]: the most bilinear taps per axis for one texel of a small frame
// copy (taps=, 2 to 8), and how many copy texels wide the averaged area is (softness=, 0 to 3; 0 reads the frame
// itself at full size, so the distance stays sharp).
const CG_MAX_TAPS: f32 = 0.234567891;
const CG_SPREAD: f32 = 0.345678912;

// The frame averaged over CG_SPREAD texels (`cell` at the centre) of a copy `n` texels across, as a copy made at the
// native size would hold it: one bilinear tap per two frame texels, up to CG_MAX_TAPS per axis. A single tap, as the
// game reads it, picks one spot of a cell that covers many frame pixels, so the copy shimmers as anything moves.
fn cg_area(cell: vec2<f32>, n: vec2<f32>) -> vec4<f32> {
    let span = vec2<f32>(textureDimensions(tex)) / n * CG_SPREAD;
    let taps = clamp(ceil(span / 2.0), vec2<f32>(1.0), vec2<f32>(CG_MAX_TAPS));
    let centre = (cell + 0.5) / n;
    var sum = vec4<f32>(0.0);
    for (var y = 0.0; y < taps.y; y += 1.0) {
        for (var x = 0.0; x < taps.x; x += 1.0) {
            let at = centre + ((vec2<f32>(x, y) + 0.5) / taps - 0.5) * CG_SPREAD / n;
            sum += textureSampleLevel(tex, samp, at, 0.0);
        }
    }
    return sum / (taps.x * taps.y);
}

struct VIn {
    @location(0) clip: vec4<f32>,
    @location(1) uv: vec2<f32>,
    @location(2) colour: vec4<f32>,
    @location(3) params: u32,
    @location(4) fog: u32,
    @location(5) fog_f: f32,
    @location(6) region: u32,
    @location(7) pattern_blend: vec3<f32>,
};
struct VOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) uv: vec2<f32>,
    @location(1) colour: vec4<f32>,
    @location(2) @interpolate(flat) params: u32,
    @location(3) @interpolate(flat) fog: u32,
    @location(4) @interpolate(linear) fog_f: f32,
    @location(5) @interpolate(flat) region: u32,
    @location(6) @interpolate(flat) pattern_blend: vec3<f32>,
    @location(7) @interpolate(linear) screen_uv: vec2<f32>,
};

@vertex
fn vs(v: VIn) -> VOut {
    var o: VOut;
    o.pos = v.clip;
    o.uv = v.uv;
    o.colour = v.colour;
    o.params = v.params;
    o.fog = v.fog;
    o.fog_f = v.fog_f;
    o.region = v.region;
    o.pattern_blend = v.pattern_blend;
    o.screen_uv = v.uv;
    return o;
}

struct FOut {
    @location(0) colour: vec4<f32>,
    @builtin(frag_depth) depth: f32,
};

@fragment
fn fs(i0: VOut) -> FOut {
    var i = i0;
    let cg_dims = textureDimensions(tex);
    if (cg_dims.x * 3584u == cg_dims.y * 4096u) {
        i.uv.x = i.uv.x * CG_REMAP_K + CG_REMAP_B;
        i.screen_uv.x = i.screen_uv.x * CG_REMAP_K + CG_REMAP_B;
    }
    var uv = i.uv;
    if ((i.params & (1u << 23u)) != 0u) {
        // Maintained simple water policy: anchor the copied scene to the
        // receiving pixel. Keep authored animated distortion within four
        // native pixels, rather than scrolling/repeating the whole scene.
        // This is screen sampling, not a second mirrored-camera render.
        let size = vec2<f32>(textureDimensions(tex));
        let at = (i.pos.xy - vec2<f32>(0.5)) / size;
        let ripple = vec2<f32>(4.0 / 512.0, 4.0 / 448.0);
        let offset = clamp(i.screen_uv - at, -ripple, ripple);
        let edge = vec2<f32>(0.5) / size;
        uv = clamp(at + offset, edge, vec2<f32>(1.0) - edge);
    }
    var t = textureSample(tex, samp, uv);
    if (i.pattern_blend.z > 0.0) {
        // Display-only atlas interpolation. Mix premultiplied colour so
        // transparent texels do not create dark edges; then run the normal
        // GS texture/alpha/depth pipeline once, not two overlapping sprites.
        let next = textureSampleLevel(tex, samp, i.uv + i.pattern_blend.xy, 0.0);
        let weight = clamp(i.pattern_blend.z, 0.0, 1.0);
        let alpha = mix(t.a, next.a, weight);
        var rgb = vec3<f32>(0.0);
        if (alpha > 0.0) { rgb = mix(t.rgb * t.a, next.rgb * next.a, weight) / alpha; }
        t = vec4<f32>(rgb, alpha);
    }
    if ((i.params & (1u << 21u)) != 0u) {
        // REGION_REPEAT: the texel (u & MINU) | MAXU, (v & MINV) | MAXV.
        let dims = vec2<u32>(textureDimensions(tex));
        let m = i.region & 0xffffu;
        let f = i.region >> 16u;
        let tc = vec2<u32>(floor(i.uv * vec2<f32>(dims)));
        let tr = min((tc & vec2<u32>(m)) | vec2<u32>(f), dims - vec2<u32>(1u));
        t = textureLoad(tex, vec2<i32>(tr), 0);
    }
    // Added to a runtime value so the compiler keeps the test for the overlay's rewrite of CG_SPREAD.
    let cg_spread = CG_SPREAD + f32(i.params & 0u);
    if ((i.params & (1u << 22u)) != 0u && cg_spread <= 0.0) {
        // Sharp: the full-size frame at this pixel instead of the small copy.
        t = textureSampleLevel(tex, samp, uv, 0.0);
    } else if ((i.params & (1u << 22u)) != 0u) {
        // A copy of the frame at a smaller size (width, height in the
        // region word), read bilinearly: each of the four texels is itself
        // the frame read bilinearly at that texel's centre.
        let n = vec2<f32>(f32(i.region & 0xffffu), f32(i.region >> 16u));
        let q = uv * n - vec2<f32>(0.5);
        let b = floor(q);
        let w = q - b;
        let hi = n - vec2<f32>(1.0);
        let t00 = cg_area(clamp(b, vec2<f32>(0.0), hi), n);
        let t10 = cg_area(clamp(b + vec2<f32>(1.0, 0.0), vec2<f32>(0.0), hi), n);
        let t01 = cg_area(clamp(b + vec2<f32>(0.0, 1.0), vec2<f32>(0.0), hi), n);
        let t11 = cg_area(clamp(b + vec2<f32>(1.0), vec2<f32>(0.0), hi), n);
        t = mix(mix(t00, t10, w.x), mix(t01, t11, w.x), w.y);
    }
    let p = i.params;
    if ((p & (1u << 27u)) != 0u) {
        let hi = max(t.r, max(t.g,t.b)); let lo = min(t.r,min(t.g,t.b));
        let delta = hi-lo;
        if (delta > 0.00001) {
            var hue = (t.g-t.b)/delta;
            if (hi == t.g) {hue = 2.0+(t.b-t.r)/delta;}
            else if (hi == t.b) {hue = 4.0+(t.r-t.g)/delta;}
            hue = fract(hue/6.0+1.11);
            let wave = clamp(abs(fract(vec3<f32>(hue)+vec3<f32>(0.0,2.0/3.0,1.0/3.0))*6.0-3.0)-1.0,vec3<f32>(0.0),vec3<f32>(1.0));
            t = vec4<f32>(vec3<f32>(lo)+delta*wave,t.a);
        }
    }
    let vc = i.colour;
    // The GS interpolates the vertex alpha as an integer, so a constant
    // stays exact; the interpolated float can land a hair below it, which
    // on an alpha test's threshold (a model fading in writes Z where it
    // passes) dithers what passes.
    let va = floor(vc.a + 1.0 / 32.0);
    // Untextured: the vertex colour is the pixel.
    var rgb = vc.rgb / 255.0;
    var a = va;
    if ((p & 8u) != 0u) {
        // The texel's alpha in GS units: textures are stored with 0x80
        // scaled to 255.
        let ta = select(t.a * 127.5, 128.0, t.a >= 1.0);
        let tcc = (p & 4u) != 0u;
        let func = p & 3u;
        if (func == 1u) {
            // DECAL
            rgb = t.rgb;
            if (tcc) { a = ta; }
        } else {
            // MODULATE, HIGHLIGHT, HIGHLIGHT2
            rgb = t.rgb * vc.rgb / 128.0;
            if (func >= 2u) { rgb = rgb + vec3<f32>(vc.a / 255.0); }
            if (tcc) {
                if (func == 0u) { a = ta * va / 128.0; }
                else if (func == 2u) { a = ta + va; }
                else { a = ta; }
            }
        }
    }
    if ((p & (1u << 26u)) != 0u) {
        // Keep grayscale artwork (white/black edges); replace its colored fill.
        let neutral = min(t.r, min(t.g, t.b));
        let chroma = max(t.r, max(t.g, t.b)) - neutral;
        rgb = vec3<f32>(neutral) + chroma * vc.rgb / 128.0;
    }
    rgb = clamp(rgb, vec3<f32>(0.0), vec3<f32>(1.0));
    if ((p & (1u << 24u)) != 0u) {
        // Maintained disconnected-HUD treatment. Preserve the texture's
        // alpha and all normal depth/blend behavior; affect only its RGB.
        rgb = vec3<f32>(dot(rgb, vec3<f32>(0.2126, 0.7152, 0.0722)));
    }
    if ((p & (1u << 18u)) != 0u) {
        // The fog stage: (Cs * F + FOGCOL * (256 - F)) >> 8.
        // Bit 20: each vertex's F, interpolated as the GS does.
        let f = select(f32((i.fog >> 24u) & 255u), floor(i.fog_f), (p & (1u << 20u)) != 0u);
        let fc = vec3<f32>(f32(i.fog & 255u), f32((i.fog >> 8u) & 255u), f32((i.fog >> 16u) & 255u));
        rgb = floor((rgb * (255.0 * f) + fc * (256.0 - f)) / 256.0) / 255.0;
    }
    if ((p & 16u) != 0u) {
        let method = (p >> 5u) & 7u;
        let r = f32((p >> 8u) & 255u);
        let ai = floor(min(a, 255.0));
        var ok = true;
        switch method {
            case 0u: { ok = false; }
            case 1u: { ok = true; }
            case 2u: { ok = ai < r; }
            case 3u: { ok = ai <= r; }
            case 4u: { ok = ai == r; }
            case 5u: { ok = ai >= r; }
            case 6u: { ok = ai > r; }
            default: { ok = ai != r; }
        }
        let fail = (p >> 16u) & 3u;
        if (!ok && (fail == 0u || fail == 2u)) {
            discard;
        }
        // The second pass of an FB_ONLY draw: the failing pixels only.
        if (ok && (p & (1u << 19u)) != 0u) {
            discard;
        }
    }
    // Alpha leaves as As / 0x80: the blend's C factor, and what the frame
    // buffer keeps as Ad.
    var o: FOut;
    o.colour = vec4<f32>(clamp(rgb, vec3<f32>(0.0), vec3<f32>(1.0)), clamp(a / 128.0, 0.0, 1.0));
    // The GS keeps Z as an integer: surfaces less than a unit apart tie,
    // and the test (GEQUAL) lets the later one through. Depth is z / 2^32,
    // exact in a float for every Z below 2^24.
    o.depth = floor(i.pos.z * 4294967296.0) / 4294967296.0;
    return o;
}
