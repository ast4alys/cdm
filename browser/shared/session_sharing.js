globalThis.CdmSessionSharing = (() => {
  const permission = {origins: ["<all_urls>"]};
  return Object.freeze({
    async enabled(api) {
      try { return await api.permissions.contains(permission); }
      catch (_) { return false; }
    },
    // Invoke synchronously from a click after checking the current grant.
    request(api) { return api.permissions.request(permission); }
  });
})();
