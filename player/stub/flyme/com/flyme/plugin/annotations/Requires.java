package com.flyme.plugin.annotations;

import java.lang.annotation.Repeatable;
import java.lang.annotation.Retention;
import java.lang.annotation.RetentionPolicy;

/** 编译期桩：与车机 com.flyme.plugin.annotations.Requires 对齐（RUNTIME）。 */
@Repeatable(Requirements.class)
@Retention(RetentionPolicy.RUNTIME)
public @interface Requires {
    Class<?> target();

    int version() default 0;
}
