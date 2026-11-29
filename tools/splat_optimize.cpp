#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <thread>
#include <vector>

// Visible IDs are unique. Their Adam state can be updated independently.
template <class Update>
static void update_rows(int count, Update update) {
    const char* configured = std::getenv("HYPERSCAPE_THREADS");
    const int available = configured ? std::atoi(configured) : int(std::thread::hardware_concurrency());
    const int threads = std::max(1, std::min({available, 8, count/25000}));
    auto run = [&](int t) {
        const int first = int(size_t(count)*t/threads);
        const int end = int(size_t(count)*(t+1)/threads);
        for (int i = first; i < end; ++i) update(i);
    };
    std::vector<std::thread> workers;
    for (int t = 1; t < threads; ++t) workers.emplace_back(run, t);
    run(0);
    for (auto& worker : workers) worker.join();
}

// Keep the same intermediate precision as the NumPy optimizer. Geometry
// moments are float32. Color's regularizer and bias correction use float64.
static inline float corrected(float value, double first, double second, double bias1, double bias2, double rate) {
    return float(double(value)-rate*(first/bias1)/(std::sqrt(second/bias2)+1.e-6));
}

extern "C" void update_refinement(int count, const int* ids, const float* gradient,
    const float* functions, int terms, float* params, const float* prior,
    float* first, float* second, float* color, float* color_first, float* color_second,
    int* observations, const double* first_bias, const double* second_bias,
    const float* regularization, const double* color_regularization, double rate) {
    const float lower[] = {-1.25f, -1.25f, -1.25f, 0.f, -.55f, -.55f, -.55f};
    const float upper[] = {.85f, .85f, .85f, 1.f, .55f, .55f, .55f};
    update_rows(count, [&](int i) {
        const int id = ids[i];
        const int age = ++observations[id];
        const double bias1 = first_bias[age], bias2 = second_bias[age];
        const float* g = gradient + 10*i;
        for (int j = 0; j < 7; ++j) {
            const auto k = 7*id+j;
            const float delta = g[j]+regularization[j]*(params[k]-prior[k]);
            const float mean = first[k] = .9f*first[k]+.1f*delta;
            const float variance = second[k] = .99f*second[k]+.01f*(delta*delta);
            params[k] = std::clamp(corrected(params[k], mean, variance, bias1, bias2, rate), lower[j], upper[j]);
        }
        for (int channel = 0; channel < 3; ++channel) {
            for (int term = 0; term < terms; ++term) {
                const auto k = (3*id+channel)*terms+term;
                const float image_delta = g[7+channel]*functions[i*terms+term];
                const double delta = double(image_delta)+double(color[k])*color_regularization[term];
                const double mean = double(.9f*color_first[k])+.1*delta;
                const double variance = double(.99f*color_second[k])+.01*(delta*delta);
                color_first[k] = float(mean);
                color_second[k] = float(variance);
                color[k] = std::clamp(corrected(color[k], mean, variance, bias1, bias2, .25*rate), -.16f, .16f);
            }
        }
    });
}

extern "C" void update_footprints(int count, const int* ids, const float* gradient,
    float* params, const float* prior, float* first, float* second, int* observations,
    const double* first_bias, const double* second_bias, const float* regularization,
    const float* bounds, double rate) {
    update_rows(count, [&](int i) {
        const int id = ids[i];
        const int age = ++observations[id];
        const double bias1 = first_bias[age], bias2 = second_bias[age];
        for (int j = 0; j < 4; ++j) {
            const auto k = 4*id+j;
            const float delta = gradient[10*i+j]+regularization[j]*(params[k]-prior[k]);
            const float mean = first[k] = .9f*first[k]+.1f*delta;
            const float variance = second[k] = .99f*second[k]+(.01f*delta)*delta;
            params[k] = std::clamp(corrected(params[k], mean, variance, bias1, bias2, rate),
                                   prior[k]-bounds[j], prior[k]+bounds[j]);
        }
        params[4*id+3] = std::clamp(params[4*id+3], 0.f, 1.f);
    });
}

// Called with the half-rounded tangent and center columns. Keep the order of
// the double-precision operations used by the NumPy reference projection.
extern "C" int reference_bounds(int count, const double* matrices, const double* support,
    int width, int height, double focal, double* low, double* high) {
    constexpr int sign_x[] = {-1, -1, 1, 1};
    constexpr int sign_y[] = {-1, 1, -1, 1};
    for (int i = 0; i < count; ++i) {
        const double* matrix = matrices + 9*i;
        if (!std::isfinite(support[i])) return 0;
        for (int j = 0; j < 9; ++j)
            if (!std::isfinite(matrix[j])) return 0;
        double depth[4];
        bool in_front = true;
        for (int j = 0; j < 4; ++j) {
            depth[j] = matrix[8] + (sign_x[j]*matrix[6] + sign_y[j]*matrix[7])*support[i];
            in_front &= depth[j]>0;
        }
        const int dims[] = {width, height};
        for (int axis = 0; axis < 2; ++axis) {
            const int offset = 3*axis;
            double lower = 0, upper = dims[axis]-1;
            if (in_front) {
                for (int j = 0; j < 4; ++j) {
                    const double coordinate = matrix[offset+2] +
                        (sign_x[j]*matrix[offset] + sign_y[j]*matrix[offset+1])*support[i];
                    const double pixel = (focal*coordinate/std::max(depth[j],1e-6)
                                          + .5*dims[axis]) - .5;
                    if (!std::isfinite(pixel)) return 0;
                    // NumPy's min/max return the last value on equal zeros.
                    if (j==0 || pixel<=lower) lower=pixel;
                    if (j==0 || pixel>=upper) upper=pixel;
                }
            }
            low[2*i+axis] = std::clamp(lower,-2e4,2e4);
            high[2*i+axis] = std::clamp(upper,-2e4,2e4);
        }
    }
    return 1;
}

extern "C" void reference_adjugate(int count, const double* matrices,
    double* adjugate, double* scale) {
    for (int i = 0; i < count; ++i) {
        const double* matrix = matrices + 9*i;
        double* result = adjugate + 9*i;
        double largest[3];
        for (int j = 0; j < 3; ++j) {
            const int a = (j+1)%3, b = (j+2)%3;
            result[3*j] = matrix[3+a]*matrix[6+b]-matrix[6+a]*matrix[3+b];
            result[3*j+1] = matrix[6+a]*matrix[b]-matrix[a]*matrix[6+b];
            result[3*j+2] = matrix[a]*matrix[3+b]-matrix[3+a]*matrix[b];
            largest[j] = std::max({std::abs(matrix[j]),std::abs(matrix[3+j]),std::abs(matrix[6+j])});
        }
        scale[i] = largest[0]*largest[1]*largest[2];
    }
}
