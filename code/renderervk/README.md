# renderervk

The Vulkan renderer, loaded with `cl_renderer vulkan`.

Its front end is a fork of `code/renderergl2`, which is copied, not shared. People
who work on the GL renderer never need to touch this directory.

## Porting GL changes

`FORK_BASE` holds the commit that `renderergl2` was last synced from. To see the GL
changes that have not been ported yet:

```
git diff $(cat code/renderervk/FORK_BASE) HEAD -- code/renderergl2
```

After porting them, set `FORK_BASE` to the commit you ported up to, and commit it
together with the port.
