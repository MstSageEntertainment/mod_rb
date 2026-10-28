/* mod_rb - run Rack applications in-process in Apache. */

/*
 * Ruby must be included before APR/httpd. Ruby's win32.h defines struct iovec
 * unguarded; APR's apr_want.h guards its identical definition behind
 * APR_IOVEC_DEFINED, so Ruby goes first and we tell APR to stand down.
 */
#include <ruby.h>
#include <ruby/version.h>

#define APR_IOVEC_DEFINED 1

#include "httpd.h"
#include "http_config.h"
#include "http_log.h"
#include "apr_strings.h"

static int modrb_post_config(apr_pool_t *pconf, apr_pool_t *plog,
                             apr_pool_t *ptemp, server_rec *s)
{
  ap_log_error(APLOG_MARK, APLOG_NOTICE, 0, s,
               "mod_rb: Ruby API %d.%d.%d, runtime %s",
               RUBY_API_VERSION_MAJOR, RUBY_API_VERSION_MINOR,
               RUBY_API_VERSION_TEENY, ruby_version);
  return OK;
}

static void modrb_register_hooks(apr_pool_t *p)
{
  ap_hook_post_config(modrb_post_config, NULL, NULL, APR_HOOK_MIDDLE);
}

AP_DECLARE_MODULE(rb) = {
    STANDARD20_MODULE_STUFF,
    NULL,                    /* per-directory config creator */
    NULL,                    /* per-directory config merger */
    NULL,                    /* per-server config creator  */
    NULL,                    /* per-server config merger  */
    NULL,                    /* command table            */
    modrb_register_hooks
};
