/* The first of two partial links for a package built with rpc_add_app(... GC).
 *
 * `ld -r --gc-sections -u app_main` keeps what app_main reaches and drops the
 * rest, but the package header is reached by nothing: the loader finds it by
 * section name. KEEP it here, or the package comes out with no header and is
 * refused. Everything else is left where ld puts it; apps_partial.ld folds the
 * result into four sections in the second link.
 */
SECTIONS
{
    .rpc_app_header : { KEEP(*(.rpc_app_header)) }
}
