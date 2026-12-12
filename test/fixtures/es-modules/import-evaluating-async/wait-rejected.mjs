import { setTimeout } from 'node:timers/promises';

await setTimeout(10);
throw new Error('rejected after await');
