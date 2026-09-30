"use strict";
// Bundled (all-in-one) deployments leave apiBaseUrl empty so the web UI calls
// its own origin. A standalone frontend install (see install.ps1) overwrites
// this file with the remote backend's origin, e.g. "https://api.example.com".
window.SERAPH_CONFIG = {
  apiBaseUrl: ""
};
