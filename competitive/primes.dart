import 'dart:io';

const int UPPER_BOUND = 5000000;
const int PREFIX = 32338;

class Node {
  Map<String, Node> children = {};
  bool terminal = false;
}

class Sieve {
  int limit;
  List<bool> prime;

  Sieve(this.limit) : prime = List<bool>.filled(limit + 1, false);

  List<int> toList() {
    final result = <int>[2, 3];
    for (int p = 5; p < limit + 1; p++) {
      if (prime[p]) {
        result.add(p);
      }
    }
    return result;
  }

  Sieve omitSquares() {
    int r = 5;
    while (r * r < limit) {
      if (prime[r]) {
        int i = r * r;
        while (i < limit) {
          prime[i] = false;
          i = i + r * r;
        }
      }
      r += 1;
    }
    return this;
  }

  void step1(int x, int y) {
    final n = (4 * x * x) + (y * y);
    if (n <= limit && (n % 12 == 1 || n % 12 == 5)) {
      prime[n] = !prime[n];
    }
  }

  void step2(int x, int y) {
    final n = (3 * x * x) + (y * y);
    if (n <= limit && n % 12 == 7) {
      prime[n] = !prime[n];
    }
  }

  void step3(int x, int y) {
    final n = (3 * x * x) - (y * y);
    if (x > y && n <= limit && n % 12 == 11) {
      prime[n] = !prime[n];
    }
  }

  void loopY(int x) {
    int y = 1;
    while (y * y < limit) {
      step1(x, y);
      step2(x, y);
      step3(x, y);
      y += 1;
    }
  }

  void loopX() {
    int x = 1;
    while (x * x < limit) {
      loopY(x);
      x += 1;
    }
  }

  Sieve calc() {
    loopX();
    return omitSquares();
  }
}

Node generateTrie(List<int> l) {
  final root = Node();
  for (final el in l) {
    Node head = root;
    final s = el.toString();
    for (int i = 0; i < s.length; i++) {
      final ch = s[i];
      if (!head.children.containsKey(ch)) {
        head.children[ch] = Node();
      }
      head = head.children[ch]!;
    }
    head.terminal = true;
  }
  return root;
}

List<int>? find(int upperBound, int prefix) {
  final primes = Sieve(upperBound).calc();
  final strPrefix = prefix.toString();
  Node head = generateTrie(primes.toList());
  for (int i = 0; i < strPrefix.length; i++) {
    final next = head.children[strPrefix[i]];
    if (next == null) {
      return null;
    }
    head = next;
  }

  final queue = <(Node, String)>[(head, strPrefix)];
  final result = <int>[];
  while (queue.isNotEmpty) {
    final (top, prefix) = queue.removeLast();
    if (top.terminal) {
      result.add(int.parse(prefix));
    }
    for (final entry in top.children.entries) {
      queue.insert(0, (entry.value, prefix + entry.key));
    }
  }

  result.sort((a, b) => a - b);
  return result;
}

bool listEquals(List<int>? a, List<int>? b) {
  if (a == null || b == null || a.length != b.length) {
    return false;
  }
  for (int i = 0; i < a.length; i++) {
    if (a[i] != b[i]) {
      return false;
    }
  }
  return true;
}

void verify() {
  final left = [2, 23, 29];
  final right = find(100, 2);
  if (!listEquals(left, right)) {
    print('$left != $right');
    exit(1);
  }
}

void main() {
  verify();
  final results = find(UPPER_BOUND, PREFIX);
  if (!listEquals(results, [323381, 323383, 3233803, 3233809, 3233851, 3233863, 3233873, 3233887, 3233897])) {
    throw StateError('AssertionError');
  }
}
