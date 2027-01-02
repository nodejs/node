// Flags: --experimental-random
'use strict';

// Values that belong to a seed must not change by accident, and must be the
// same on all platforms. If a change is intended, kStateVersion in
// lib/util/random.js has to be changed as well.

require('../common');
const assert = require('node:assert');
const { endianness } = require('node:os');
const { crc32 } = require('node:zlib');
const { SeededRandom } = require('node:util/random');

const expected = {
  'uniform 0,1': 1495660792,
  'uniform -3,7': 2680826525,
  'int 1,6': 2733481905,
  'int 0,1099511627776': 1747147065,
  'normal 0,1': 278754510,
  'logNormal 0,1': 1953733584,
  'exponential 1': 1289368568,
  'pareto 1,2': 2332465340,
  'weibull 1,2': 2539101599,
  'cauchy 0,1': 633225828,
  'logistic 0,1': 969727198,
  'laplace 0,1': 633677409,
  'gumbel 0,1': 772824119,
  'rayleigh 1': 1216943363,
  'triangular 0,4,1': 4001608173,
  'irwinHall 2.5': 3928031881,
  'bates 4': 1565670225,
  'bernoulli 0.3': 2154031076,
  'geometric 0.2': 1022263204,
  'gamma 0.5': 1287978106,
  'gamma 7': 4000472281,
  'chiSquared 3': 4022742959,
  'beta 2,3': 1510492095,
  'studentT 5': 3057603326,
  'fisherF 4,9': 816917525,
  'poisson 4': 3838876342,
  'poisson 100': 642328391,
  'poisson 1e12': 3572006219,
  'binomial 20,0.7': 3899383501,
  'binomial 1e12,0.4': 1239582626,
  'negativeBinomial 5,0.4': 118040814,
  'zipf 100,1.1': 1016413806,
  'zipf 1e6,1.1': 3965752843,
  'zipf 1125899906842624,0.5': 2499954726,
  'hypergeometric 50,20,10': 1189923778,
  'vonMises 0,1e-9': 2773385445,
  'vonMises 0,2': 3005619134,
  'vonMises 0,1e7': 4033218853,
  'weighted [1,2,3]': 1820367757,
  'empirical [1,2,5]': 2028433217,
  'empirical [1,2,5],{"interpolate":true}': 926335423,
  'empirical [1,2,5],{"weights":[1,2,3]}': 3953903276,
  'multinomial 1000,[1,2,3]': 3639092229,
  'dirichlet [0.5,2]': 3487944525,
  'multivariateNormal [0,1],[[2,1],[1,2]]': 4081851976,
  'poisson 268435456': 2129446636,
  'poisson 1125899906842624': 246016064,
  'binomial 536870912,0.5': 3159136831,
  'binomial 1125899906842624,0.3': 587073373,
  'binomial 1125899906842624,1e-14': 1675631363,
  'negativeBinomial 0.7,1e-12': 3104213065,
  'negativeBinomial 5,1e-40': 1037530470,
  'geometric 3e-16': 3060642801,
  'fisherF 0.01,5': 3948118390,
  'fisherF 1,9': 3480892019,
  'fisherF 1e-310,1': 1540434033,
  'studentT 0.01': 3533479533,
  'studentT 1.3': 4085899051,
  'gamma 0.01': 2074130326,
  'beta 1e308,1e307': 2834464055,
  'triangular 0,1e200,3e199': 3283829717,
  'logNormal 705,2': 3589486099,
  'vonMises 1e18,2': 4291277008,
  'other': 486842427,
  'more': 524020144,
};

const actual = {};
for (const key of Object.keys(expected)) {
  if (key === 'other' || key === 'more') continue;
  const [name, json] = key.split(' ');
  const sampler = new SeededRandom('stability')[name](...JSON.parse(`[${json}]`));
  const size = sampler.size ?? 1;
  // Enough to include alias tables.
  const values = sampler.fill(new Float64Array(4000 * size));
  const bytes = Buffer.from(values.buffer);
  // The checksums are those of little-endian numbers.
  if (endianness() === 'BE') bytes.swap64();
  actual[key] = crc32(bytes);
}
const random = new SeededRandom('stability');
actual.other = crc32(JSON.stringify([
  random.random(),
  random.pick([1, 2, 3, 4, 5]),
  random.choose([1, 2, 3, 4, 5], 3),
  random.choose([1, 2, 3, 4, 5], 3, { weights: [1, 2, 3, 4, 5] }),
  random.shuffle([1, 2, 3, 4, 5]),
  random.fork('a').random(),
  random.normal().truncate(1, 2).sample(),
]));
actual.more = crc32(JSON.stringify([
  [...random.bytes(new Uint8Array(100))],
  [...random.bytes(new Uint8Array(300), { compressibility: 0.5 })],
  [...random.permutation(5)],
  random.permutation(5000).get(1),
  random.permutation(2 ** 50).get(1),
  random.arrivals(5).take(5).toArray(),
  random.arrivals((time) => time, { maxRate: 9, end: 9 }).take(5).toArray(),
  [...random.mixture([random.normal(), random.int(1, 6)], [1, 2])
    .fill(new Float64Array(20))],
  random.arrivals(random.gamma(2), { interval: 1 }).take(5).toArray(),
]));
assert.deepStrictEqual(actual, expected);
