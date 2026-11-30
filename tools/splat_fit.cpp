#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <thread>
#include <vector>
#if defined(__SSE2__) && !defined(__FMA__)
#define HYPERSCAPE_PACKED_RGB
#include <xmmintrin.h>
#endif

// Split the image into horizontal bands and spread them over threads. A pixel is
// only touched by its own band, so blending needs no locks. Each thread handles
// bands t, t+T, t+2T, ... and keeps its own gradient sums, so results are
// deterministic for a given thread count.
static int thread_count(int h) {
    const char* env = std::getenv("HYPERSCAPE_THREADS");
    int threads = env ? std::atoi(env) : int(std::thread::hardware_concurrency());
    return std::max(1, std::min({threads, 64, std::max(1, h/16)}));
}

template <class Work>
static void run_bands(int h, int threads, Work work) {
    const int bands = threads*4;
    auto run = [&](int t) {
        for (int band = t; band < bands; band += threads)
            work(t, h*band/bands, h*(band+1)/bands);
    };
    if (threads == 1) { run(0); return; }
    std::vector<std::thread> pool;
    for (int t = 1; t < threads; ++t) pool.emplace_back(run, t);
    run(0);
    for (auto& thread : pool) thread.join();
}

// Pixels a splat can reach: d = [dx dy] M [dx dy]^T <= limit, where M holds the
// inverse covariance. limit already accounts for the opacity cutoff, so pixels
// outside it would be discarded anyway. A small margin keeps rounding identical.
static inline float reach(float opacity, float cutoff, float support) {
    if (!(opacity > cutoff)) return -1;
    return std::min(support, 2*std::log(opacity/cutoff))*1.001f+1e-3f;
}
static inline float row_extent(float limit, float i00, float i01, float i11) {
    const float det = i00*i11-i01*i01;
    return limit > 0 && det > 0 ? std::sqrt(limit*i00/det) : -1;
}
static inline bool row_span(float dy, float cx, float limit, float i00, float i01, float i11, int w, int& x0, int& x1) {
    const float b = i01*dy;
    const float disc = b*b-i00*(i11*dy*dy-limit);
    if (disc < 0 || i00 <= 0) return false;
    const float r = std::sqrt(disc);
    x0 = std::max(0, int(std::ceil(cx+(-b-r)/i00)));
    x1 = std::min(w-1, int(std::floor(cx+(-b+r)/i00)));
    return x0 <= x1;
}

// Count still-visible pixels per 16x16 tile inside one band, so a splat whose
// whole footprint is already covered can be skipped without visiting pixels.
struct TileCoverage {
    int x_tiles = 0, y0 = 0, y1 = 0;
    std::vector<int> alive;
    void reset(int w, int band0, int band1) {
        x_tiles = (w+15)/16; y0 = band0; y1 = band1;
        alive.assign(size_t(x_tiles)*((band1-band0+15)/16), 0);
        for (int y = band0; y < band1; ++y)
            for (int tx = 0; tx < x_tiles; ++tx)
                alive[size_t((y-band0)/16)*x_tiles+tx] += std::min(16, w-tx*16);
    }
    bool any(int x0, int x1, int ya, int yb) const {
        for (int ty = (ya-y0)/16; ty <= (yb-y0)/16; ++ty)
            for (int tx = x0/16; tx <= x1/16; ++tx)
                if (alive[size_t(ty)*x_tiles+tx]) return true;
        return false;
    }
    void covered(int x, int y) { --alive[size_t((y-y0)/16)*x_tiles+x/16]; }
};
static inline float column_extent(float limit, float i00, float i01, float i11) {
    const float det = i00*i11-i01*i01;
    return limit > 0 && det > 0 ? std::sqrt(limit*i11/det) : -1;
}

struct ViewSplat {
    float x,y,xx,xy,yy,r,g,b;
};
struct PixelBounds {
    int left = 0, right = -1, top = 0, bottom = -1;
};

static inline PixelBounds footprint_bounds(float x, float y, float limit,
    float i00, float i01, float i11, int w, int h) {
    const float ey = row_extent(limit, i00, i01, i11);
    if (ey < 0) return {};
    const int top = std::max(0, int(std::ceil(y-ey)));
    const int bottom = std::min(h-1, int(std::floor(y+ey)));
    if (top > bottom) return {};
    const float ex = column_extent(limit, i00, i01, i11);
    return {std::max(0, int(std::floor(x-ex))-1),
            std::min(w-1, int(std::ceil(x+ex))+1), top, bottom};
}

struct Footprint {
    float inv00,inv01,inv11,opacity,limit;
    PixelBounds bounds;
};
extern "C" void raster_fit(int count,const ViewSplat* data,const int* ids,
    int w,int h,const float* log_scale,const float* alpha,
    const float* target,float* out,float* grad_scale,float* grad_alpha) {
    std::vector<Footprint> footprints(count);
    std::vector<int> active;
    active.reserve(count);
    for(int i=0;i<count;i++) {
        const float limit=reach(alpha[ids[i]],1.f/255,9);
        if (limit < 0) continue;
        const auto& s=data[i];
        const float size=std::exp(2*log_scale[ids[i]]);
        const float a=s.xx*size+.3f,b=s.xy*size,c=s.yy*size+.3f;
        const float inv=1/(a*c-b*b);
        auto& f = footprints[i];
        f = {c*inv, -b*inv, a*inv, alpha[ids[i]], limit, {}};
        f.bounds = footprint_bounds(s.x, s.y, limit, f.inv00, f.inv01, f.inv11, w, h);
        if (f.bounds.left <= f.bounds.right && f.bounds.top <= f.bounds.bottom)
            active.push_back(i);
    }
    // Render front to back. Replay the same blend in the backward pass so we
    // can recover the contribution of later splats without storing pixel lists.
    const int threads = thread_count(h);
    std::vector<float> prefix;
    if (target) {
        prefix.resize(size_t(w)*h*4);
        for (int i=0;i<w*h;i++) prefix[i*4+3]=1;
    }
    const size_t stride = active.size()*2;
    std::vector<float> sums(target ? size_t(threads)*stride : 0);
    run_bands(h, threads, [&](int t, int band0, int band1) {
        float* thread_sums = target && stride ? sums.data()+size_t(t)*stride : nullptr;
        TileCoverage tiles;
        for(int pass=0;pass<(target?2:1);pass++) {
            tiles.reset(w,band0,band1);
            for(size_t slot = 0; slot < active.size(); ++slot) {
                const int i = active[slot];
                const auto& f=footprints[i];const auto& s=data[i];
                const auto& bounds = f.bounds;
                const int y0 = std::max(band0, bounds.top), y1 = std::min(band1-1, bounds.bottom);
                if (y0 > y1 || !tiles.any(bounds.left, bounds.right, y0, y1)) continue;
                float ga=0,gs=0;
                for(int y=y0;y<=y1;y++){int x0,x1;if(!row_span(y-s.y,s.x,f.limit,f.inv00,f.inv01,f.inv11,w,x0,x1))continue;for(int x=x0;x<=x1;x++) {
                    const int k=(y*w+x)*4;
                    float* p=(pass?prefix.data():out)+k;
                    const float trans=p[3];
                    if(trans<.001f)continue;
                    const float dx=x-s.x,dy=y-s.y;
                    const float u=f.inv00*dx+f.inv01*dy,v=f.inv01*dx+f.inv11*dy;
                    const float d=u*dx+v*dy;
                    if(d>9)continue;
                    const float kernel=std::exp(-.5f*d),a=std::min(.999f,f.opacity*kernel);
                    if(a<1.f/255)continue;
                    float weight=0;
#ifdef HYPERSCAPE_PACKED_RGB
                    // Blend the RGB channels together. Keep the alpha update and
                    // the order of the three gradient additions unchanged.
                    const __m128 color = _mm_setr_ps(s.r, s.g, s.b, 0.f);
                    const __m128 updated = _mm_add_ps(_mm_loadu_ps(p),
                        _mm_mul_ps(_mm_set1_ps(trans*a),color));
                    _mm_storeu_ps(p, updated);
                    if (pass) {
                        const __m128 residual = _mm_sub_ps(_mm_loadu_ps(out+k),_mm_loadu_ps(target+k));
                        const __m128 loss = _mm_min_ps(
                            _mm_max_ps(residual, _mm_set1_ps(-.08f)), _mm_set1_ps(.08f));
                        const __m128 behind = _mm_div_ps(_mm_sub_ps(_mm_loadu_ps(out+k),updated),
                            _mm_set1_ps(1-a));
                        const __m128 contrast = _mm_sub_ps(_mm_mul_ps(_mm_set1_ps(trans),color),behind);
                        alignas(16) float derivatives[4];
                        _mm_store_ps(derivatives,_mm_mul_ps(loss,contrast));
                        for (int channel = 0; channel < 3; ++channel) weight += derivatives[channel];
                    }
#else
                    const float color[]={s.r,s.g,s.b};
                    for(int channel=0;channel<3;channel++) {
                        p[channel]+=trans*a*color[channel];
                        if(pass) {
                            const float residual=out[k+channel]-target[k+channel];
                            const float image_grad=std::clamp(residual,-.08f,.08f);
                            // The part after this splat is attenuated by (1-a).
                            weight+=image_grad*(trans*color[channel]-(out[k+channel]-p[channel])/(1-a));
                        }
                    }
#endif
                    p[3]*=1-a;
                    if(p[3]<.001f)tiles.covered(x,y);
                    if(pass) {
                        ga+=weight*kernel;
                        gs+=weight*a*(d-.3f*(u*u+v*v));
                    }
                }}
                if(pass) {thread_sums[2*slot]+=ga;thread_sums[2*slot+1]+=gs;}
            }
        }
    });
    if (target && stride) {
        for (int t=0;t<threads;t++) {
            const float* thread_sums=sums.data()+size_t(t)*stride;
            for (size_t slot = 0; slot < active.size(); ++slot) {
                const int id = ids[active[slot]];
                grad_alpha[id] += thread_sums[2*slot];
                grad_scale[id] += thread_sums[2*slot+1];
            }
        }
    }
}

// After dividing by z, the opacity cutoff bounds (a*a+b*b)/(z*z).
// Expanding that inequality in ray coordinates gives a 2D conic. Use its
// scanline roots only to skip impossible pixels; the original per-pixel
// arithmetic still decides coverage.
struct RayConic {
    double xx = 0, xy = 0, x = 0, yy = 0, y = 0, constant = 0;

    RayConic(const float* splat, double left, double right, double top, double bottom) {
        const double alpha = splat[4];
        const double inverse_length = splat[18];
        if (!(alpha >= .0625 && alpha <= 2 && inverse_length >= 0 && inverse_length <= 1)) return;
        // Relax the exact opacity threshold to cover its float operations.
        const double q = 9*(1-(1.0/255)/alpha)+1e-4;
        if (!(1-q*inverse_length > .25)) return;
        const double limit = q/(1-q*inverse_length);
        const double a0 = splat[8], a1 = splat[9], a2 = splat[10];
        const double b0 = splat[11], b1 = splat[12], b2 = splat[13];
        const double z0 = splat[14], z1 = splat[15], z2 = splat[16];
        const double max_x = std::max(std::abs(left), std::abs(right));
        const double max_y = std::max(std::abs(top), std::abs(bottom));
        const double a = std::abs(a0)*max_x + std::abs(a1)*max_y + std::abs(a2);
        const double b = std::abs(b0)*max_x + std::abs(b1)*max_y + std::abs(b2);
        const double z = std::abs(z0)*max_x + std::abs(z1)*max_y + std::abs(z2);
        // A ray denominator close to zero is poorly conditioned. Keep the
        // original traversal when the rectangle includes that singularity.
        const double min_z = std::min(z0*left, z0*right)+std::min(z1*top, z1*bottom)+z2;
        if (!(min_z > std::max(1e-15, 1e-5*z))) return;
        const double scale = a*a+b*b+limit*z*z;
        if (!(scale > 1e-20 && scale < 1e20)) return;
        const double curvature = a0*a0+b0*b0-limit*z0*z0;
        if (!(curvature > 1e-8*scale)) return;
        xx = curvature;
        xy = a0*a1+b0*b1-limit*z0*z1;
        x = a0*a2+b0*b2-limit*z0*z2;
        yy = a1*a1+b1*b1-limit*z1*z1;
        y = a1*a2+b1*b2-limit*z1*z2;
        // The scale is an absolute bound even where the affine ray evaluation
        // cancels. The slack also covers error in the expanded polynomial.
        constant = a2*a2+b2*b2-limit*z2*z2 - 1e-5*scale;
    }

    bool trim(const std::vector<float>& rays, double py, int& left, int& right) const {
        if (xx == 0) return true;
        const double half_linear = xy*py+x;
        const double c = (yy*py+2*y)*py+constant;
        const double disc = half_linear*half_linear-xx*c;
        if (disc < 0) return false;
        const double radius = std::sqrt(disc);
        const double low = (-half_linear-radius)/xx;
        const double high = (-half_linear+radius)/xx;
        if (low > rays[right] || high < rays[left]) return false;
        if (low > rays[left])
            left = int(std::lower_bound(rays.begin()+left, rays.begin()+right+1, low)-rays.begin());
        if (high < rays[right])
            right = int(std::upper_bound(rays.begin()+left, rays.begin()+right+1, high)-rays.begin())-1;
        return left <= right;
    }
};

// RayQuadratic reference rasterization, using precomputed view-space support.
extern "C" void draw_native_quad(int count, const float* splats, int w, int h, float focal, float* output) {
    std::vector<float> ray_x(w), ray_y(h);
    for (int x = 0; x < w; ++x) ray_x[x] = (x+.5f-w*.5f)/focal;
    for (int y = 0; y < h; ++y) ray_y[y] = (y+.5f-h*.5f)/focal;

    std::vector<PixelBounds> bounds(count);
    std::vector<RayConic> conics;
    std::vector<int> conic_index(count, -1);
    for (int i = 0; i < count; ++i) {
        const float* s = splats+i*19;
        bounds[i] = {std::max(0, int(std::ceil(s[0]))), std::min(w-1, int(std::floor(s[1]))),
                     std::max(0, int(std::ceil(s[2]))), std::min(h-1, int(std::floor(s[3])))};
        if (bounds[i].right-bounds[i].left >= 48 && bounds[i].bottom >= bounds[i].top) {
            conic_index[i] = int(conics.size());
            const auto& box = bounds[i];
            conics.emplace_back(s, ray_x[box.left], ray_x[box.right], ray_y[box.top], ray_y[box.bottom]);
        }
    }
    run_bands(h, thread_count(h), [&](int, int band0, int band1) {
    for (int i=0; i<count; ++i) {
        const auto& box = bounds[i];
        const int top = std::max(band0, box.top), bottom = std::min(band1-1, box.bottom);
        if (top > bottom || box.left > box.right) continue;
        const float* s = splats+i*19;
        for (int y=top; y<=bottom; ++y) {
            const float py = ray_y[y];
            int left = box.left, right = box.right;
            const int conic = conic_index[i];
            if (conic >= 0 && !conics[conic].trim(ray_x, py, left, right)) continue;
            for (int x=left; x<=right; ++x) {
                float* pixel=output+4*(y*w+x);
                if (pixel[3]<.001f) continue;
                const float px = ray_x[x];
                const float a=s[8]*px+s[9]*py+s[10];
                const float b=s[11]*px+s[12]*py+s[13];
                const float z=s[14]*px+s[15]*py+s[16];
                if (z<=0 || std::abs(a)>s[17]*z || std::abs(b)>s[17]*z) continue;
                const float uvSquared=(a*a+b*b)/(z*z);
                const float opacity=s[4]*(1-uvSquared/(1+s[18]*uvSquared)/9);
                if (opacity<1.f/255) continue;
                for (int k=0;k<3;++k) pixel[k]+=pixel[3]*opacity*s[5+k];
                pixel[3]*=1-opacity;
            }
        }
    }
    });
}
struct RefineSplat {
    float x, y, jx[3], jy[3], r, g, b;
};

struct Projected {
    float x, y, vx[3], vy[3], inv00, inv01, inv11, limit, rgb[3];
    PixelBounds bounds;
};

// Each parameter row contains three log-scale offsets, opacity, three position
// offsets in local splat units, and three view-space RGB offsets.
template <bool coverage_only>
static void raster_refine_impl(int count, const RefineSplat* data, int w, int h,
    const float* params, const float* target, float* out, float* gradient,
    float filter, float cutoff, float support, float clip_error) {
    std::vector<Projected> footprints(count);
    std::vector<int> active;
    active.reserve(count);
    for (int i = 0; i < count; ++i) {
        const float* p = params + 10*i;
        const float limit = reach(p[3], cutoff, support);
        if (limit < 0) continue;
        const auto& splat = data[i];
        auto& projected = footprints[i];
        projected.x = splat.x;
        projected.y = splat.y;
        float xx = filter, xy = 0, yy = filter;
        for (int axis = 0; axis < 3; ++axis) {
            const float size = std::exp(p[axis]);
            const float vx = projected.vx[axis] = splat.jx[axis]*size;
            const float vy = projected.vy[axis] = splat.jy[axis]*size;
            xx += vx*vx;
            xy += vx*vy;
            yy += vy*vy;
            projected.x += splat.jx[axis]*p[4+axis];
            projected.y += splat.jy[axis]*p[4+axis];
        }
        float determinant = xx*yy-xy*xy;
        if (determinant <= 1e-5f*xx*yy) {
            // The expanded Gram determinant is stable for long, thin splats.
            determinant = filter*(xx+yy-filter);
            for (int j = 0; j < 3; ++j) {
                for (int k = j+1; k < 3; ++k) {
                    const float minor = projected.vx[j]*projected.vy[k]-projected.vx[k]*projected.vy[j];
                    determinant += minor*minor;
                }
            }
        }
        const float inv = 1/determinant;
        projected.inv00 = yy*inv;
        projected.inv01 = -xy*inv;
        projected.inv11 = xx*inv;
        projected.limit = limit;
        projected.bounds = footprint_bounds(projected.x, projected.y, limit,
            projected.inv00, projected.inv01, projected.inv11, w, h);
        const auto& box = projected.bounds;
        if (box.left > box.right || box.top > box.bottom) continue;
        active.push_back(i);
        projected.rgb[0] = std::max(0.f,splat.r+p[7]);
        projected.rgb[1] = std::max(0.f,splat.g+p[8]);
        projected.rgb[2] = std::max(0.f,splat.b+p[9]);
    }

    // Replay the contributors in their original order to recover the color
    // behind each splat. A bounded cache avoids finding them a second time.
    std::vector<float> prefix;
    if (target) {
        prefix.resize(size_t(w)*h*4);
        for (int i = 0; i < w*h; ++i) prefix[i*4+3] = 1;
    }
    const int threads = thread_count(h);
    constexpr int gradient_columns = coverage_only ? 4 : 10;
    const size_t stride = active.size()*gradient_columns;
    std::vector<float> sums(target ? size_t(threads)*stride : 0);
    run_bands(h, threads, [&](int t, int band0, int band1) {
        float* thread_sums = target && stride ? sums.data()+size_t(t)*stride : nullptr;
        TileCoverage tiles;
        struct PixelContribution { uint32_t coordinates; float kernel; };
        struct ContributionSpan { int slot; size_t end; };
        // Cap the pixel cache at 128 MiB across workers and 8 MiB per worker.
        // A band that exceeds its budget uses the ordinary second raster pass.
        const size_t worker_limit = std::min(size_t(1)<<20, (size_t(1)<<24)/threads);
        const size_t event_limit = std::min(size_t(64)*w*(band1-band0), worker_limit);
        std::vector<PixelContribution> events;
        std::vector<ContributionSpan> groups;
        bool recording = target;
        if (recording) events.reserve(event_limit);

#ifdef HYPERSCAPE_PACKED_RGB
        // The loss depends on the completed image and the target. Compute it
        // once per pixel, then reuse it for every contributor during replay.
        const int band_start = band0*w*4;
        std::vector<float> loss_gradient;
#endif
        auto differentiate = [&](int i, const Projected& f, int k, float u, float v,
                                 float kernel, float alpha, float* g) {
            float* pixel = prefix.data()+k;
            const float transmittance = pixel[3];
            const float contribution = transmittance*alpha;
            float opacity_gradient = 0;
#ifdef HYPERSCAPE_PACKED_RGB
            const float* loss = loss_gradient.data() + k-band_start;
            // Compute the independent RGB terms in parallel. Sum them in the
            // original order and use packed IEEE division at float precision.
            const __m128 rgb = _mm_setr_ps(f.rgb[0], f.rgb[1], f.rgb[2], 0.f);
            const __m128 updated = _mm_add_ps(_mm_loadu_ps(pixel),
                                             _mm_mul_ps(_mm_set1_ps(contribution), rgb));
            _mm_storeu_ps(pixel, updated);
            const __m128 behind = _mm_div_ps(_mm_sub_ps(_mm_loadu_ps(out+k), updated),
                                              _mm_set1_ps(1-alpha));
            const __m128 contrast = _mm_sub_ps(_mm_mul_ps(_mm_set1_ps(transmittance), rgb), behind);
            alignas(16) float derivatives[4];
            _mm_store_ps(derivatives, _mm_mul_ps(_mm_loadu_ps(loss), contrast));
            for (int c = 0; c < 3; ++c) opacity_gradient += derivatives[c];
            if constexpr (!coverage_only) {
                for (int c = 0; c < 3; ++c) {
                    if (f.rgb[c] > 0 || loss[c] < 0)
                        g[7+c] += loss[c]*contribution;
                }
            }
#else
            for (int channel = 0; channel < 3; ++channel) {
                pixel[channel] += contribution*f.rgb[channel];
                const float residual = std::min(out[k+channel],1.f)-target[k+channel];
                const float image_gradient = std::clamp(residual,-clip_error,clip_error)
                    *(out[k+channel] > 1.f && residual > 0 ? .1f : 1.f);
                const float behind = (out[k+channel]-pixel[channel])/(1-alpha);
                opacity_gradient += image_gradient*(transmittance*f.rgb[channel]-behind);
                if constexpr (!coverage_only) {
                    if (f.rgb[channel] > 0 || image_gradient < 0)
                        g[7+channel] += image_gradient*contribution;
                }
            }
#endif
            pixel[3] *= 1-alpha;
            g[3] += opacity_gradient*kernel;
            for (int axis = 0; axis < 3; ++axis) {
                const float direction = f.vx[axis]*u+f.vy[axis]*v;
                g[axis] += opacity_gradient*alpha*direction*direction;
                if constexpr (!coverage_only)
                    g[4+axis] += opacity_gradient*alpha*(data[i].jx[axis]*u+data[i].jy[axis]*v);
            }
        };
        for (int pass = 0; pass < (target ? 2 : 1); ++pass) {
#ifdef HYPERSCAPE_PACKED_RGB
            if (pass) {
                const int band_end = band1*w*4;
                loss_gradient.resize(band_end-band_start);
                for (int k = band_start; k < band_end; k += 4) {
                    for (int c = 0; c < 3; ++c) {
                        const float residual = std::min(out[k+c],1.f)-target[k+c];
                        loss_gradient[k-band_start+c] = std::clamp(residual,-clip_error,clip_error)
                            *(out[k+c] > 1.f && residual > 0 ? .1f : 1.f);
                    }
                }
            }
#endif
            if (pass && recording) {
                size_t first = 0;
                for (const auto& group : groups) {
                    const int i = active[group.slot];
                    const auto& f = footprints[i];
                    float g[10] = {};
                    for (; first < group.end; ++first) {
                        const auto& event = events[first];
                        const int x = int(event.coordinates & 65535), y = int(event.coordinates >> 16);
                        const float dx = x-f.x, dy = y-f.y;
                        const float u = f.inv00*dx+f.inv01*dy;
                        const float v = f.inv01*dx+f.inv11*dy;
                        const float alpha = std::min(.999f,params[10*i+3]*event.kernel);
                        differentiate(i, f, (y*w+x)*4, u, v, event.kernel, alpha, g);
                    }
                    for (int j = 0; j < gradient_columns; ++j)
                        thread_sums[gradient_columns*group.slot+j] += g[j];
                }
                break;
            }
            tiles.reset(w, band0, band1);
            for (size_t slot = 0; slot < active.size(); ++slot) {
                const int i = active[slot];
                const auto& f = footprints[i];
                const auto& bounds = f.bounds;
                const int y0 = std::max(band0, bounds.top), y1 = std::min(band1-1, bounds.bottom);
                if (y0 > y1 || !tiles.any(bounds.left, bounds.right, y0, y1)) continue;
                const float* p = params+10*i;
                float g[10] = {};
                for (int y = y0; y <= y1; ++y) {
                    int x0, x1;
                    if (!row_span(y-f.y, f.x, f.limit, f.inv00, f.inv01, f.inv11, w, x0, x1)) continue;
                    for (int x = x0; x <= x1; ++x) {
                        const int k = (y*w+x)*4;
                        float* pixel = (pass ? prefix.data() : out)+k;
                        const float transmittance = pixel[3];
                        if (transmittance < .001f) continue;
                        const float dx = x-f.x, dy = y-f.y;
                        const float u = f.inv00*dx+f.inv01*dy;
                        const float v = f.inv01*dx+f.inv11*dy;
                        const float d = u*dx+v*dy;
                        if (d > support) continue;
                        const float kernel = std::exp(-.5f*d);
                        const float alpha = std::min(.999f,p[3]*kernel);
                        if (alpha < cutoff) continue;
                        if (pass) {
                            differentiate(i, f, k, u, v, kernel, alpha, g);
                        } else {
                            const float contribution = transmittance*alpha;
                            for (int c = 0; c < 3; ++c) pixel[c] += contribution*f.rgb[c];
                            pixel[3] *= 1-alpha;
                            if (recording && events.size() < event_limit)
                                events.push_back({(uint32_t(y)<<16)|uint32_t(x), kernel});
                            else if (recording)
                                recording = false;
                        }
                        if (pixel[3] < .001f) tiles.covered(x, y);
                    }
                }
                if (!pass && recording && events.size() != (groups.empty() ? 0 : groups.back().end))
                    groups.push_back({int(slot), events.size()});
                if (pass)
                    for (int j = 0; j < gradient_columns; ++j)
                        thread_sums[gradient_columns*slot+j] += g[j];
            }
        }
    });
    if (target) {
        std::fill(gradient, gradient+size_t(count)*10, 0.f);
        if (stride) {
            for (int t = 0; t < threads; ++t) {
                const float* thread_sums = sums.data()+size_t(t)*stride;
                for (size_t slot = 0; slot < active.size(); ++slot) {
                    float* row = gradient+size_t(active[slot])*10;
                    for (int j = 0; j < gradient_columns; ++j)
                        row[j] += thread_sums[gradient_columns*slot+j];
                }
            }
        }
    }
}

extern "C" void raster_refine(int count, const RefineSplat* data, int w, int h,
    const float* params, const float* target, float* out, float* gradient,
    float filter, float cutoff, float support, float clip_error) {
    raster_refine_impl<false>(count, data, w, h, params, target, out, gradient,
                             filter, cutoff, support, clip_error);
}

extern "C" void raster_coverage(int count, const RefineSplat* data, int w, int h,
    const float* params, const float* target, float* out, float* gradient,
    float filter, float cutoff, float support, float clip_error) {
    raster_refine_impl<true>(count, data, w, h, params, target, out, gradient,
                            filter, cutoff, support, clip_error);
}
