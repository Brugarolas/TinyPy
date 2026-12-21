# The Computer Language Benchmarks Game
# https://salsa.debian.org/benchmarksgame-team/benchmarksgame/
#
# contributed by Antoine Pitrou
# modified by Dominique Wahli and Daniel Nanz
# modified by Joerg Baumann
# remove parallelization
# translated to Julia

function make_tree(d)
    if d > 0
        d -= 1
        return (make_tree(d), make_tree(d))
    end

    return (nothing, nothing)
end

function check_tree(node)
    l, r = node

    if l === nothing
        return 1
    else
        return 1 + check_tree(l) + check_tree(r)
    end
end

function make_check(d)
    return check_tree(make_tree(d))
end

function main(n, min_depth=4)
    max_depth = max(min_depth + 2, n)
    stretch_depth = max_depth + 1

    println(
        "stretch tree of depth $(stretch_depth)\t check: ",
        make_check(stretch_depth)
    )

    long_lived_tree = make_tree(max_depth)

    mmd = max_depth + min_depth

    for d in min_depth:2:(stretch_depth - 1)
        i = 2 ^ (mmd - d)
        cs = 0

        for _ in 1:i
            cs += make_check(d)
        end

        println("$(i)\t trees of depth $(d)\t check: $(cs)")
    end

    println(
        "long lived tree of depth $(max_depth)\t check: ",
        check_tree(long_lived_tree)
    )
end

main(16)
