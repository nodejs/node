'use strict';

// Experimental implementation of the Fetch Server API.
// https://fetch-server.proposal.wintertc.org/

const {
  ObjectFreeze,
} = primordials;

const { ServerResponse } = require('internal/http/serve/response');
const { serve } = require('internal/http/serve/server');

module.exports = ObjectFreeze({
  ServerResponse,
  serve,
});
