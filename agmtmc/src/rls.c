/* Pillar III: recursive least squares filter.
 *
 * The AGM image codec fuses a bank of predictors with a preconditioned
 * diagonal Kalman RLS filter. AGMtMC reuses the same idea for its *runtime
 * policies*: the filter learns, online, which execution strategy costs the
 * least for the workload it is looking at (interpreted vs specialised
 * dispatch vs native compilation).
 */
#include "agmtmc.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define RLS_MAX 16

AgmRls *agmt_rls_new(int ntheta, double lambda) {
    if (ntheta < 1) ntheta = 1;
    if (ntheta > RLS_MAX) ntheta = RLS_MAX;
    AgmRls *r = agmt_xmalloc(sizeof(AgmRls));
    memset(r, 0, sizeof(*r));
    r->n = ntheta;
    r->ntheta = ntheta;
    r->lambda = lambda > 0 ? lambda : 0.99;
    r->ids = agmt_xmalloc(sizeof(int64_t) * (size_t)ntheta);
    r->costs = agmt_xmalloc(sizeof(double) * (size_t)ntheta);
    for (int i = 0; i < ntheta; i++) { r->ids[i] = -1; r->costs[i] = 0.0; }
    for (int i = 0; i < RLS_MAX; i++) {
        for (int j = 0; j < RLS_MAX; j++) r->p[i][j] = 0.0;
        r->theta[i] = 0.0;
    }
    for (int i = 0; i < ntheta; i++) r->p[i][i] = 1000.0;
    return r;
}

void agmt_rls_free(AgmRls *rls) {
    if (!rls) return;
    free(rls->ids);
    free(rls->costs);
    free(rls);
}

double agmt_rls_predict(AgmRls *rls, const double *x) {
    double y = 0.0;
    for (int i = 0; i < rls->ntheta; i++) y += rls->theta[i] * x[i];
    return y;
}

void agmt_rls_update(AgmRls *rls, const double *x, double y) {
    double px[RLS_MAX];
    double denom = rls->lambda;
    for (int i = 0; i < rls->ntheta; i++) {
        double s = 0.0;
        for (int j = 0; j < rls->ntheta; j++) s += rls->p[i][j] * x[j];
        px[i] = s;
        denom += x[i] * s;
    }
    if (denom <= 1e-12) denom = 1e-12;
    double k[RLS_MAX];
    for (int i = 0; i < rls->ntheta; i++) k[i] = px[i] / denom;

    double pred = 0.0;
    for (int i = 0; i < rls->ntheta; i++) pred += rls->theta[i] * x[i];
    double err = y - pred;

    for (int i = 0; i < rls->ntheta; i++) rls->theta[i] += k[i] * err;

    for (int i = 0; i < rls->ntheta; i++) {
        for (int j = 0; j < rls->ntheta; j++) {
            rls->p[i][j] = (rls->p[i][j] - k[i] * px[j]) / rls->lambda;
        }
    }
    /* keep the covariance matrix numerically sane */
    for (int i = 0; i < rls->ntheta; i++) {
        if (rls->p[i][i] < 1e-9) rls->p[i][i] = 1e-9;
        if (rls->p[i][i] > 1e9) rls->p[i][i] = 1e9;
    }
}
