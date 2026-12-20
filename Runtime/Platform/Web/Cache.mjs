// Keep one version per absolute URL. A failed download never replaces a good entry.
export function createCache(fetcher = (...args) => fetch(...args)) {
    const store = open();
    async function open() {
        try
        {
            return await globalThis.caches?.open("sailor");
        }
        catch
        {
            return null; // Storage can be disabled even in a secure context.
        }
    }

    return {
        async load(file, hashes, options) {
            const hash = hashes?.[file];
            const cache = hash && await store;
            const key = cache && new URL(file, location.href).href;
            if (cache)
            {
                const hit = await cache.match(key).catch(() => null);
                options?.signal?.throwIfAborted();
                if (hit?.headers.get("X-Sailor-Hash") === hash)
                {
                    return hit;
                }
            }

            // A CDN may still serve the previous build at this URL.
            const response = await fetcher(file, { ...options, cache: "no-store", integrity: hash ?? "" });
            if (cache && response.status === 200 && !options?.signal?.aborted)
            {
                try
                {
                    const copy = response.clone();
                    const headers = new Headers(copy.headers);
                    headers.set("X-Sailor-Hash", hash);
                    await cache.put(key, new Response(copy.body, { headers }));
                }
                catch
                {
                    // Quota failures must not interrupt gameplay.
                }
            }
            options?.signal?.throwIfAborted();
            return response;
        }
    };
}
