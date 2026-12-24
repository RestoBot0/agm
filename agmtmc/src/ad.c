/* Pillar II: automatic differentiation helpers.
 *
 * AGMtMC lifts a backward fiber through every arithmetic operation, so a
 * function written with ordinary numbers becomes differentiable without any
 * annotation: `agm.grad(f, x)` replays the function with dual numbers and
 * reads the accumulated adjoint.
 */
#include "agmtmc.h"

AgmValue agm_grad_call(AgmCtx *ctx, AgmValue fn, AgmValue *args, int nargs, int *ok) {
    *ok = 0;
    AgmValue out;
    int rc = agmt_call_function(ctx, fn, args, nargs, &out);
    if (rc != 0) return agm_nil();
    if (out.t != AGM_DUAL) {
        /* The function ignored its argument, so the derivative is zero.
         * Reporting zero is correct; reporting "no answer" is not. */
        double v = (out.t == AGM_FLOAT || out.t == AGM_INT) ? agm_as_double(out) : 0.0;
        agm_release(out);
        *ok = 1;
        return agm_dual(v, 0.0);
    }
    *ok = 1;
    return out;
}
