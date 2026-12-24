Vendored from https://github.com/iced-rs/winit at revision
`05b8ff17a06562f0a10bb46e6eaacbe2a95cb5ed`, the revision previously pinned by Iced.

The web event loop defers reentrant page teardown until its active event
iteration releases the runner borrow. The existing exit flag drives the normal
loop termination path.
