const UPPER_BOUND = 5000000;
const PREFIX = 32338;

class Node {
  constructor() {
    this.children = new Map();
    this.terminal = false;
  }
}

class Sieve {
  constructor(limit) {
    this.limit = limit;
    this.prime = new Array(limit + 1).fill(false);
  }

  toList() {
    const result = [2, 3];
    for (let p = 5; p < this.limit + 1; p++) {
      if (this.prime[p]) {
        result.push(p);
      }
    }
    return result;
  }

  omitSquares() {
    let r = 5;
    while (r * r < this.limit) {
      if (this.prime[r]) {
        let i = r * r;
        while (i < this.limit) {
          this.prime[i] = false;
          i = i + r * r;
        }
      }
      r += 1;
    }
    return this;
  }

  step1(x, y) {
    const n = (4 * x * x) + (y * y);
    if (n <= this.limit && (n % 12 === 1 || n % 12 === 5)) {
      this.prime[n] = !this.prime[n];
    }
  }

  step2(x, y) {
    const n = (3 * x * x) + (y * y);
    if (n <= this.limit && n % 12 === 7) {
      this.prime[n] = !this.prime[n];
    }
  }

  step3(x, y) {
    const n = (3 * x * x) - (y * y);
    if (x > y && n <= this.limit && n % 12 === 11) {
      this.prime[n] = !this.prime[n];
    }
  }

  loopY(x) {
    let y = 1;
    while (y * y < this.limit) {
      this.step1(x, y);
      this.step2(x, y);
      this.step3(x, y);
      y += 1;
    }
  }

  loopX() {
    let x = 1;
    while (x * x < this.limit) {
      this.loopY(x);
      x += 1;
    }
  }

  calc() {
    this.loopX();
    return this.omitSquares();
  }
}

function generateTrie(l) {
  const root = new Node();
  for (const el of l) {
    let head = root;
    for (const ch of String(el)) {
      if (!head.children.has(ch)) {
        head.children.set(ch, new Node());
      }
      head = head.children.get(ch);
    }
    head.terminal = true;
  }
  return root;
}

function find(upperBound, prefix) {
  const primes = new Sieve(upperBound).calc();
  const strPrefix = String(prefix);
  let head = generateTrie(primes.toList());
  for (const ch of strPrefix) {
    head = head.children.get(ch);
    if (head === undefined) {
      return null;
    }
  }

  const queue = [[head, strPrefix]];
  const result = [];
  while (queue.length > 0) {
    const [top, prefix] = queue.pop();
    if (top.terminal) {
      result.push(parseInt(prefix, 10));
    }
    for (const [ch, v] of top.children) {
      queue.unshift([v, prefix + ch]);
    }
  }

  result.sort((a, b) => a - b);
  return result;
}

function listEquals(a, b) {
  return a !== null && b !== null && a.length === b.length && a.every((v, i) => v === b[i]);
}

function verify() {
  const left = [2, 23, 29];
  const right = find(100, 2);
  if (!listEquals(left, right)) {
    console.log(`${left} != ${right}`);
    process.exit(1);
  }
}

verify();
const results = find(UPPER_BOUND, PREFIX);
if (!listEquals(results, [323381, 323383, 3233803, 3233809, 3233851, 3233863, 3233873, 3233887, 3233897])) {
  throw new Error('AssertionError');
}
